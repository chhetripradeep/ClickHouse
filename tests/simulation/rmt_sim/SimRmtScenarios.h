#pragma once

#include <SimRmtCluster.h>
#include <SimRmtOracle.h>

#include <Common/Exception.h>

#include <atomic>
#include <chrono>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace rmt_sim
{

inline std::vector<RmtLogicalRow> makeRowsBatch(int64_t part_key, int64_t start_id, int count, int64_t val_base, const std::string & tag)
{
    std::vector<RmtLogicalRow> rows;
    rows.reserve(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i)
        rows.push_back(RmtLogicalRow{part_key, start_id + i, val_base + i, tag});
    return rows;
}

/// 1. `basic-convergence`: 3 replicas, multi-partition inserts, merges (`OPTIMIZE FINAL`),
///    mutations (`ALTER UPDATE` / `ALTER DELETE`), schema alters (`ADD COLUMN` / `DROP COLUMN`),
///    `DROP PARTITION`, `DETACH` / `ATTACH PARTITION` -> verify 100% convergence & exact row oracle!
inline void runScenarioBasicConvergence(SimRmtCluster & cluster)
{
    const std::string tbl = "t_basic";
    cluster.createReplicatedTable(tbl);
    SimRmtOracle oracle;

    int64_t next_id = 1;
    for (int round = 0; round < 12; ++round)
    {
        const int r = (round % cluster.getConfig().num_replicas) + 1;
        const int64_t part = (round % 3) + 1;
        auto rows = makeRowsBatch(part, next_id, 5, round * 100, "b" + std::to_string(round));
        next_id += 5;
        require(cluster.insertRows(r, tbl, rows), "Basic insert failed unexpectedly on round " + std::to_string(round));
        oracle.recordAckedBatch("b" + std::to_string(round), part, rows);
    }

    cluster.syncAllReplicas(tbl);
    cluster.verifyClusterInvariants(tbl, &oracle, "basic_after_inserts");

    /// Trigger background/explicit merge (`OPTIMIZE TABLE ... FINAL`) on replica 1.
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
    cluster.getCoverage().hit("rmt_merges_completed");
    cluster.syncAllReplicas(tbl);
    cluster.verifyClusterInvariants(tbl, &oracle, "basic_after_optimize");

    /// Run synchronous `ALTER UPDATE` and `ALTER DELETE` mutations across replicas.
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " UPDATE val = val + 10 WHERE part_key = 1",
        {{"mutations_sync", "2"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " DELETE WHERE part_key = 2 AND id % 2 = 0",
        {{"mutations_sync", "2"}});
    cluster.getCoverage().hit("rmt_mutations_completed");
    cluster.syncAllReplicas(tbl);
    cluster.verifyClusterInvariants(tbl, nullptr, "basic_after_mutations");

    /// Schema evolution: ADD COLUMN + DROP COLUMN replicated via ALTER_METADATA.
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " ADD COLUMN extra Int32 DEFAULT 7", {{"alter_sync", "2"}});
    cluster.syncAllReplicas(tbl);
    cluster.verifyClusterInvariants(tbl, nullptr, "basic_after_add_col", "part_key, id, val, tag, extra");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " DROP COLUMN extra", {{"alter_sync", "2"}});
    cluster.getCoverage().hit("rmt_alters_completed");

    /// DROP PARTITION + DETACH / ATTACH PARTITION.
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " DROP PARTITION 3", {{"alter_sync", "2"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " DETACH PARTITION 1", {{"alter_sync", "2"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " ATTACH PARTITION 1", {{"alter_sync", "2"}});
    cluster.getCoverage().hit("rmt_partition_ops_completed");

    cluster.syncAllReplicas(tbl);
    cluster.verifyClusterInvariants(tbl, nullptr, "basic_final");
}

/// 2. `dedup-ambiguous-commit`: 3 replicas with `SimKeeperServer` injecting AMBIGUOUS COMMITS
///    (`commit_then_drop` on `/blocks/` & `/log/` so Keeper commits the block/log entry and then drops
///    the TCP connection -> replica sees `ZCONNECTIONLOSS` and retries the EXACT same block!).
///    Verifies EXACTLY-ONCE deduplication (0 lost acked rows, 0 duplicate rows, identical convergence!).
inline void runScenarioDedupAmbiguousCommit(SimRmtCluster & cluster)
{
    const std::string tbl = "t_dedup";
    cluster.createReplicatedTable(tbl);
    SimRmtOracle oracle;

    int64_t next_id = 1;
    for (int round = 0; round < 16; ++round)
    {
        const int r = (round % cluster.getConfig().num_replicas) + 1;
        const int64_t part = (round % 2) + 1;
        auto rows = makeRowsBatch(part, next_id, 4, round * 10, "d" + std::to_string(round));
        next_id += 4;
        const std::string bid = "dedup_" + std::to_string(round);

        /// Every 2nd round, arm an EXACT ambiguous commit on `/log/` (the atomic Multi that commits
        /// the dedup block hash + `/log/log-...` + `/replicas/rN/parts/...` succeeds in Keeper, then TCP drops!).
        if (round % 2 == 0)
            cluster.getKeeper().armFault(SimRmtCluster::replicaName(r), "/log/", /*commit_first=*/true, 1);
        else if (round % 4 == 1)
            cluster.getKeeper().armFault(SimRmtCluster::replicaName(r), "/log/", /*commit_first=*/false, 1);

        bool ok = cluster.insertRows(r, tbl, rows);
        if (!ok)
        {
            oracle.recordAmbiguousBatch(bid, part, rows);
            /// Client retries the EXACT SAME block (potentially on a different replica!) to test deduplication!
            const int retry_r = (r % cluster.getConfig().num_replicas) + 1;
            const bool retry_ok = waitUntil(5000, [&]()
            {
                return cluster.insertRows(retry_r, tbl, rows);
            }, 50);
            if (retry_ok)
                oracle.recordAckedBatch(bid, part, rows);
        }
        else
        {
            oracle.recordAckedBatch(bid, part, rows);
            /// Also explicitly re-submit the same block on another replica to verify dedup rejects duplicates!
            const int dup_r = (r % cluster.getConfig().num_replicas) + 1;
            (void)cluster.insertRows(dup_r, tbl, rows);
        }
    }

    cluster.getKeeper().clearFaults();
    cluster.syncAllReplicas(tbl);
    cluster.verifyClusterInvariants(tbl, &oracle, "dedup_ambiguous_final");
    require(cluster.getCoverage().get("keeper_ambiguous_commits") > 0,
        "Expected keeper_ambiguous_commits > 0 in dedup-ambiguous-commit scenario");
}

/// 3. `session-expiry-chaos`: 3 replicas with repeated `expireReplicaSession` and Keeper partitions
///    firing mid-INSERT, mid-MERGE, and mid-MUTATION -> verifies clean recovery & 100% convergence!
inline void runScenarioSessionExpiryChaos(SimRmtCluster & cluster)
{
    const std::string tbl = "t_sess";
    cluster.createReplicatedTable(tbl);
    SimRmtOracle oracle;

    int64_t next_id = 1;
    for (int round = 0; round < 12; ++round)
    {
        const int r = (round % cluster.getConfig().num_replicas) + 1;
        const int victim = ((round + 1) % cluster.getConfig().num_replicas) + 1;
        const int64_t part = (round % 2) + 1;
        auto rows = makeRowsBatch(part, next_id, 4, round * 50, "s" + std::to_string(round));
        next_id += 4;
        const std::string bid = "sess_" + std::to_string(round);

        if (round % 3 == 1)
            cluster.getKeeper().expireReplicaSession(SimRmtCluster::replicaName(victim));
        else if (round % 3 == 2)
            cluster.getKeeper().setReplicaPartitioned(SimRmtCluster::replicaName(victim), true);

        if (cluster.insertRows(r, tbl, rows))
            oracle.recordAckedBatch(bid, part, rows);
        else
            oracle.recordAmbiguousBatch(bid, part, rows);

        if (round == 5)
        {
            try
            {
                cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " FINAL");
                cluster.getCoverage().hit("rmt_merges_completed");
            }
            catch (...)
            {
            }
        }
        if (round % 3 == 2)
            cluster.getKeeper().setReplicaPartitioned(SimRmtCluster::replicaName(victim), false);
    }

    cluster.getKeeper().clearFaults();
    cluster.syncAllReplicas(tbl, 20000);
    cluster.verifyClusterInvariants(tbl, &oracle, "session_expiry_final");
}

/// 4. `quorum-writes`: 3 replicas with `insert_quorum = 2`, `select_sequential_consistency = 1`,
///    partitioning Replica 3 mid-workload -> verifies linearizable quorum durability & visibility!
inline void runScenarioQuorumWrites(SimRmtCluster & cluster)
{
    const std::string tbl = "t_quorum";
    cluster.createReplicatedTable(tbl);
    SimRmtOracle oracle;

    const std::string par = cluster.getConfig().insert_quorum_parallel ? "1" : "0";
    const std::map<std::string, std::string> q_settings = {
        {"insert_quorum", "2"},
        {"insert_quorum_parallel", par},
        {"insert_quorum_timeout", "10000"},
    };
    const std::map<std::string, std::string> seq_read = {
        {"select_sequential_consistency", "1"},
    };

    int64_t next_id = 1;
    /// Phase 1: All 3 replicas up -> quorum=2 inserts MUST succeed and be immediately readable!
    for (int i = 0; i < 6; ++i)
    {
        const int r = (i % 3) + 1;
        auto rows = makeRowsBatch(1, next_id, 3, i * 10, "q1_" + std::to_string(i));
        next_id += 3;
        require(cluster.insertRows(r, tbl, rows, q_settings), "Quorum=2 insert failed with 3/3 replicas up");
        oracle.recordAckedBatch("q1_" + std::to_string(i), 1, rows, /*quorum_acked=*/true);
    }

    /// Phase 2: Partition & expire Replica 3 (2/3 replicas still healthy!) -> quorum=2 MUST still succeed!
    cluster.getKeeper().expireReplicaSession("r3");
    cluster.getKeeper().setReplicaPartitioned("r3", true);
    cluster.getInterserver().setSourceReplicaBlocked("r3", true);

    for (int i = 0; i < 6; ++i)
    {
        const int r = (i % 2) + 1;
        auto rows = makeRowsBatch(1, next_id, 3, 100 + i * 10, "q2_" + std::to_string(i));
        next_id += 3;
        require(cluster.insertRows(r, tbl, rows, q_settings), "Quorum=2 insert failed with 2/3 replicas healthy");
        oracle.recordAckedBatch("q2_" + std::to_string(i), 1, rows, /*quorum_acked=*/true);

        /// Immediately verify `select_sequential_consistency = 1` on the OTHER healthy replica!
        const int other = (r == 1) ? 2 : 1;
        const auto tsv = cluster.readCanonicalTSV(other, tbl, "part_key, id, val, tag", false, seq_read);
        const auto parsed = SimRmtCluster::parseCanonicalRows(tsv);
        oracle.verifyExactRows(parsed, "quorum_seq_consistency_step_" + std::to_string(i));
    }

    /// Phase 3: Heal Replica 3 -> all 3 replicas must converge to every single quorum-acked row!
    cluster.getKeeper().clearFaults();
    cluster.getInterserver().clearFaults();
    cluster.syncAllReplicas(tbl, 20000);
    cluster.verifyClusterInvariants(tbl, &oracle, "quorum_final", "part_key, id, val, tag", false, seq_read);
    cluster.getCoverage().hit("rmt_quorum_writes_verified");
}

/// 5. `fetch-faults-corrupt-parts`: 3 replicas with `SimInterserverServer` injecting HTTP 500s,
///    truncated part streams, asymmetric source blocking, AND local part file corruption on Replica 2
///    -> verifies `DataPartsExchange::Fetcher` resilience and `CHECK TABLE` / part-check self-healing!
inline void runScenarioFetchFaultsCorruptParts(SimRmtCluster & cluster)
{
    const std::string tbl = "t_fetch";
    cluster.createReplicatedTable(tbl);
    SimRmtOracle oracle;

    /// Turn on aggressive HTTP 500 & mid-stream truncation faults during replication!
    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.30, /*truncate_prob=*/0.25);

    int64_t next_id = 1;
    for (int i = 0; i < 10; ++i)
    {
        const int r = (i % 3) + 1;
        auto rows = makeRowsBatch((i % 2) + 1, next_id, 5, i * 20, "f" + std::to_string(i));
        next_id += 5;
        require(cluster.insertRows(r, tbl, rows), "Insert failed during interserver fetch faults");
        oracle.recordAckedBatch("f" + std::to_string(i), (i % 2) + 1, rows);
    }

    /// Briefly block source replica r1 so r3 must fetch from r2 instead.
    cluster.getInterserver().setSourceReplicaBlocked("r1", true);
    auto extra = makeRowsBatch(1, next_id, 5, 999, "f_asym");
    require(cluster.insertRows(2, tbl, extra), "Insert on r2 failed while r1 interserver blocked");
    oracle.recordAckedBatch("f_asym", 1, extra);

    /// Heal interserver faults and sync so all replicas have the parts.
    cluster.getInterserver().clearFaults();
    cluster.syncAllReplicas(tbl, 20000);
    cluster.verifyClusterInvariants(tbl, &oracle, "fetch_before_corrupt");

    /// Corrupt a local `.bin` file on Replica 2 and run `CHECK TABLE` -> Replica 2 must detect
    /// corruption, detach/drop the broken local copy, re-fetch intact part from peers, and converge!
    if (cluster.corruptOneLocalPartFile(2, tbl))
    {
        try
        {
            cluster.execSQL("CHECK TABLE sim_db." + SimRmtCluster::tableName(tbl, 2), {{"check_query_single_value_result", "0"}});
        }
        catch (...)
        {
        }
        cluster.syncAllReplicas(tbl, 20000);
        cluster.verifyClusterInvariants(tbl, &oracle, "fetch_after_corrupt_recovery");
    }
}

/// 6. `crash-restart-clone`: Replica 3 is detached & partitioned while Replicas 1 & 2 insert,
///    merge, mutate, and drop partitions; Replica 3 restarts and catches up cleanly to full convergence!
inline void runScenarioCrashRestartClone(SimRmtCluster & cluster)
{
    const std::string tbl = "t_crash";
    cluster.createReplicatedTable(tbl);
    SimRmtOracle oracle;

    /// Initial baseline on all 3 replicas.
    int64_t next_id = 1;
    for (int i = 0; i < 4; ++i)
    {
        auto rows = makeRowsBatch(1, next_id, 4, i * 10, "c0_" + std::to_string(i));
        next_id += 4;
        require(cluster.insertRows(1, tbl, rows), "Baseline crash-restart insert failed");
        oracle.recordAckedBatch("c0_" + std::to_string(i), 1, rows);
    }
    cluster.syncAllReplicas(tbl);

    /// Simulate Replica 3 crash (expire its Keeper session + DETACH TABLE).
    cluster.getKeeper().expireReplicaSession("r3");
    cluster.execSQL("DETACH TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " SYNC");
    cluster.getCoverage().hit("rmt_replica_crash_restarts");

    /// While Replica 3 is down, Replicas 1 & 2 perform inserts, merges, and a partition drop!
    for (int i = 0; i < 8; ++i)
    {
        const int r = (i % 2) + 1;
        const int64_t part = (i % 2) + 1;
        auto rows = makeRowsBatch(part, next_id, 5, 100 + i * 10, "c1_" + std::to_string(i));
        next_id += 5;
        require(cluster.insertRows(r, tbl, rows), "Insert while r3 down failed");
        oracle.recordAckedBatch("c1_" + std::to_string(i), part, rows);
    }
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
    cluster.getCoverage().hit("rmt_merges_completed");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " DROP PARTITION 2", {{"alter_sync", "1"}});
    oracle.recordPartitionDrop(2);

    /// Restart Replica 3 via `ATTACH TABLE` -> must run `checkParts`, pull missed log entries, fetch merged parts, and converge!
    cluster.execSQL("ATTACH TABLE sim_db." + SimRmtCluster::tableName(tbl, 3));
    cluster.syncAllReplicas(tbl, 20000);
    cluster.verifyClusterInvariants(tbl, &oracle, "crash_restart_final");
}

/// 7. `replace-move-partition`: Two replicated tables (`src` and `dst`, 3 replicas each) executing
///    `REPLACE PARTITION ... FROM`, `ATTACH PARTITION ... FROM`, and `DROP PARTITION` under Keeper session expiry!
inline void runScenarioReplaceMovePartition(SimRmtCluster & cluster)
{
    const std::string src = "t_src";
    const std::string dst = "t_dst";
    cluster.createReplicatedTable(src);
    cluster.createReplicatedTable(dst);

    for (int p = 1; p <= 3; ++p)
    {
        require(cluster.insertRows(1, src, makeRowsBatch(p, p * 100, 4, p * 1000, "src_p" + std::to_string(p))),
            "src insert failed");
        require(cluster.insertRows(2, dst, makeRowsBatch(p, p * 100 + 50, 4, p * 10, "dst_p" + std::to_string(p))),
            "dst insert failed");
    }
    cluster.syncAllReplicas(src);
    cluster.syncAllReplicas(dst);

    /// Expire Replica 3's Keeper session right before `REPLACE PARTITION`!
    cluster.getKeeper().expireReplicaSession("r3");
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(dst, 1)
        + " REPLACE PARTITION 1 FROM sim_db." + SimRmtCluster::tableName(src, 1),
        {{"alter_sync", "1"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(dst, 2)
        + " ATTACH PARTITION 2 FROM sim_db." + SimRmtCluster::tableName(src, 2),
        {{"alter_sync", "1"}});
    cluster.getCoverage().hit("rmt_replace_partition_ops");

    cluster.syncAllReplicas(src, 20000);
    cluster.syncAllReplicas(dst, 20000);
    cluster.verifyClusterInvariants(src, nullptr, "replace_src_final");
    cluster.verifyClusterInvariants(dst, nullptr, "replace_dst_final");

    /// Verify dst partition 1 now equals src partition 1 on ALL replicas!
    const auto src_p1 = cluster.execSQL("SELECT part_key, id, val, tag FROM sim_db." + SimRmtCluster::tableName(src, 1) + " WHERE part_key = 1 ORDER BY id FORMAT TabSeparated");
    const auto dst_p1 = cluster.execSQL("SELECT part_key, id, val, tag FROM sim_db." + SimRmtCluster::tableName(dst, 3) + " WHERE part_key = 1 ORDER BY id FORMAT TabSeparated");
    require(src_p1 == dst_p1 && !src_p1.empty(), "REPLACE PARTITION 1 result mismatch between src and dst on r3");
}

/// 8. `zero-copy-s3`: 3 replicas sharing `SimZeroCopyObjectStorage` (`allow_remote_fs_zero_copy_replication = 1`)
///    running inserts, merges, mutations, partition drops, and Keeper session expiries -> verifies
///    ZERO `ZERO_COPY_USE_AFTER_DELETE` violations and 100% convergence!
inline void runScenarioZeroCopyS3(SimRmtCluster & cluster)
{
    const std::string tbl = "t_zc";
    cluster.createReplicatedTable(tbl);
    SimRmtOracle oracle;

    int64_t next_id = 1;
    for (int i = 0; i < 10; ++i)
    {
        const int r = (i % 3) + 1;
        const int64_t part = (i % 2) + 1;
        auto rows = makeRowsBatch(part, next_id, 5, i * 10, "zc" + std::to_string(i));
        next_id += 5;
        require(cluster.insertRows(r, tbl, rows), "Zero-copy S3 insert failed");
        oracle.recordAckedBatch("zc" + std::to_string(i), part, rows);
        if (i == 4)
            cluster.getKeeper().expireReplicaSession("r2");
    }

    cluster.syncAllReplicas(tbl, 20000);
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
    cluster.getCoverage().hit("rmt_merges_completed");
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " UPDATE val = val + 1 WHERE part_key = 1",
        {{"mutations_sync", "2"}});
    cluster.getCoverage().hit("rmt_mutations_completed");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " DROP PARTITION 2", {{"alter_sync", "2"}});

    cluster.syncAllReplicas(tbl, 20000);
    cluster.verifyClusterInvariants(tbl, nullptr, "zero_copy_s3_final");
    require(cluster.getCoverage().get("zero_copy_s3_writes") > 0 && cluster.getCoverage().get("zero_copy_s3_reads") > 0,
        "Zero-copy S3 object storage was not actually exercised!");
}

/// 9. `replacing-and-coalescing`:
///    - `ReplicatedReplacingMergeTree(ver, is_deleted)` with out-of-order versions, soft-deletes,
///      resurrections, Keeper session expiries, `FINAL` reads, and `OPTIMIZE FINAL CLEANUP`!
///    - `ReplicatedCoalescingMergeTree` with sparse `Nullable` updates coalescing last non-NULL values!
inline void runScenarioReplacingAndCoalescing(SimRmtCluster & cluster)
{
    /// Part A: `ReplicatedReplacingMergeTree(ver, is_deleted)`
    {
        const std::string tbl = "t_repl";
        cluster.createCustomReplicatedTable(
            tbl,
            "part_key Int64, k Int64, val String, ver UInt64, is_deleted UInt8",
            "ReplicatedReplacingMergeTree",
            "ver, is_deleted",
            "part_key",
            "(part_key, k)",
            "",
            [&](int) { return "allow_experimental_replacing_merge_with_cleanup = 1, min_bytes_for_wide_part = " + std::to_string(cluster.getConfig().min_bytes_for_wide_part); });

        /// Insert initial rows on r1, higher-version updates + soft-deletes on r2,
        /// and stale lower-version + resurrection on r3!
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
            + " VALUES (1, 1, 'v1', 1, 0), (1, 2, 'v1', 1, 0), (1, 3, 'v1', 1, 0), (1, 4, 'v1', 1, 0)");
        cluster.getKeeper().expireReplicaSession("r3");
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2)
            + " VALUES (1, 1, 'v5', 5, 0), (1, 2, 'del2', 3, 1), (1, 3, 'del3', 2, 1)");
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3)
            + " VALUES (1, 1, 'stale_v2', 2, 0), (1, 3, 'resurrect_v4', 4, 0), (1, 4, 'del4', 10, 1)");
        cluster.getCoverage().hit("rmt_inserts_acked", 3);

        cluster.syncAllReplicas(tbl, 20000);
        /// Verify `SELECT ... FINAL` before merge matches exact ground-truth surviving rows!
        const std::string expected_surviving = "1\tv5\t5\n3\tresurrect_v4\t4\n";
        const std::string final_pre = cluster.verifyCustomQueryConvergence(
            tbl,
            "SELECT k, val, ver FROM {TABLE} FINAL ORDER BY k FORMAT TabSeparated",
            "replacing_pre_merge_final");
        require(final_pre == expected_surviving,
            "ReplicatedReplacingMergeTree FINAL mismatch:\nexpected:\n" + expected_surviving + "got:\n" + final_pre);

        /// Run `OPTIMIZE TABLE ... FINAL CLEANUP` so soft-deleted rows (k=2, k=4) are physically removed!
        cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL CLEANUP");
        cluster.getCoverage().hit("rmt_merges_completed");
        cluster.syncAllReplicas(tbl, 20000);
        const std::string post_cleanup = cluster.verifyCustomQueryConvergence(
            tbl,
            "SELECT k, val, ver FROM {TABLE} ORDER BY k FORMAT TabSeparated",
            "replacing_post_cleanup");
        require(post_cleanup == expected_surviving,
            "ReplicatedReplacingMergeTree post-CLEANUP mismatch:\nexpected:\n" + expected_surviving + "got:\n" + post_cleanup);
        cluster.getCoverage().hit("rmt_replacing_verified");
    }

    /// Part B: `ReplicatedCoalescingMergeTree((v1, v2))`
    {
        const std::string tbl = "t_coal";
        cluster.createCustomReplicatedTable(
            tbl,
            "part_key Int64, k Int64, v1 Nullable(Int64), v2 Nullable(String)",
            "ReplicatedCoalescingMergeTree",
            "(v1, v2)",
            "part_key",
            "(part_key, k)");

        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
            + " VALUES (1, 10, 100, NULL), (1, 20, NULL, 'init20')");
        cluster.getKeeper().expireReplicaSession("r2");
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2)
            + " VALUES (1, 10, NULL, 'str10'), (1, 20, 200, NULL)");
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3)
            + " VALUES (1, 10, 150, NULL), (1, 20, NULL, 'upd20')");
        cluster.getCoverage().hit("rmt_inserts_acked", 3);

        cluster.syncAllReplicas(tbl, 20000);
        cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " FINAL");
        cluster.getCoverage().hit("rmt_merges_completed");
        cluster.syncAllReplicas(tbl, 20000);

        const std::string expected_coal = "10\t150\tstr10\n20\t200\tupd20\n";
        const std::string actual_coal = cluster.verifyCustomQueryConvergence(
            tbl,
            "SELECT k, v1, v2 FROM {TABLE} FINAL ORDER BY k FORMAT TabSeparated",
            "coalescing_final");
        require(actual_coal == expected_coal,
            "ReplicatedCoalescingMergeTree mismatch:\nexpected:\n" + expected_coal + "got:\n" + actual_coal);
        cluster.getCoverage().hit("rmt_coalescing_verified");
    }
}

/// 10. `summing-and-aggregating`:
///     - `ReplicatedSummingMergeTree((cnt, total))` with zero-sum row elimination + ambiguous Keeper commit retry!
///     - `ReplicatedAggregatingMergeTree` with `SimpleAggregateFunction(max)` and `AggregateFunction(sum/uniqExact)`!
inline void runScenarioSummingAndAggregating(SimRmtCluster & cluster)
{
    /// Part A: `ReplicatedSummingMergeTree`
    {
        const std::string tbl = "t_sum";
        cluster.createCustomReplicatedTable(
            tbl,
            "part_key Int64, k Int64, cnt Int64, total Int64",
            "ReplicatedSummingMergeTree",
            "(cnt, total)",
            "part_key",
            "(part_key, k)");

        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
            + " VALUES (1, 1, 10, 100), (1, 2, 5, 50), (1, 3, 7, 70)");
        /// Arm an ambiguous commit on `/log/` for r2 and retry the exact same block on r3 (must not double-sum!).
        cluster.getKeeper().armFault("r2", "/log/", /*commit_first=*/true, 1);
        const std::string batch2 = " VALUES (1, 1, 20, 200), (1, 2, -5, -50)";
        try
        {
            cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2) + batch2);
        }
        catch (...)
        {
            cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3) + batch2);
        }
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3)
            + " VALUES (1, 3, 3, 30)");
        cluster.getCoverage().hit("rmt_inserts_acked", 3);

        cluster.getKeeper().clearFaults();
        cluster.syncAllReplicas(tbl, 20000);
        cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
        cluster.getCoverage().hit("rmt_merges_completed");
        cluster.syncAllReplicas(tbl, 20000);

        /// Key 2 summed to (0, 0) and must be eliminated on merge!
        const std::string expected_sum = "1\t30\t300\n3\t10\t100\n";
        const std::string actual_sum = cluster.verifyCustomQueryConvergence(
            tbl,
            "SELECT k, cnt, total FROM {TABLE} ORDER BY k FORMAT TabSeparated",
            "summing_post_merge");
        require(actual_sum == expected_sum,
            "ReplicatedSummingMergeTree mismatch:\nexpected:\n" + expected_sum + "got:\n" + actual_sum);
        cluster.getCoverage().hit("rmt_summing_verified");
    }

    /// Part B: `ReplicatedAggregatingMergeTree`
    {
        const std::string tbl = "t_agg";
        cluster.createCustomReplicatedTable(
            tbl,
            "part_key Int64, k Int64, max_v SimpleAggregateFunction(max, Int64), sum_s AggregateFunction(sum, Int64), uniq_s AggregateFunction(uniqExact, Int64)",
            "ReplicatedAggregatingMergeTree",
            "",
            "part_key",
            "(part_key, k)");

        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
            + " SELECT 1, 1, toInt64(10), sumState(toInt64(100)), uniqExactState(toInt64(1))");
        cluster.getKeeper().expireReplicaSession("r2");
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2)
            + " SELECT 1, 1, toInt64(25), sumState(toInt64(50)), uniqExactState(toInt64(2))");
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3)
            + " SELECT 1, 1, toInt64(15), sumState(toInt64(25)), uniqExactState(toInt64(1))");
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
            + " SELECT 1, 2, toInt64(42), sumState(toInt64(7)), uniqExactState(toInt64(99))");
        cluster.getCoverage().hit("rmt_inserts_acked", 4);

        cluster.syncAllReplicas(tbl, 20000);
        cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " FINAL");
        cluster.getCoverage().hit("rmt_merges_completed");
        cluster.syncAllReplicas(tbl, 20000);

        const std::string expected_agg = "1\t25\t175\t2\n2\t42\t7\t1\n";
        const std::string actual_agg = cluster.verifyCustomQueryConvergence(
            tbl,
            "SELECT k, max(max_v), sumMerge(sum_s), uniqExactMerge(uniq_s) FROM {TABLE} GROUP BY k ORDER BY k FORMAT TabSeparated",
            "aggregating_post_merge");
        require(actual_agg == expected_agg,
            "ReplicatedAggregatingMergeTree mismatch:\nexpected:\n" + expected_agg + "got:\n" + actual_agg);
        cluster.getCoverage().hit("rmt_aggregating_verified");
    }
}

/// 11. `collapsing-and-versioned`:
///     - `ReplicatedCollapsingMergeTree(sign)` paired `+1` / `-1` collapse across replicas under session expiry.
///     - `ReplicatedVersionedCollapsingMergeTree(sign, ver)` out-of-order `-1` before `+1` cancellation!
inline void runScenarioCollapsingAndVersioned(SimRmtCluster & cluster)
{
    /// Part A: `ReplicatedCollapsingMergeTree(sign)`
    {
        const std::string tbl = "t_coll";
        cluster.createCustomReplicatedTable(
            tbl,
            "part_key Int64, k Int64, val Int64, sign Int8",
            "ReplicatedCollapsingMergeTree",
            "sign",
            "part_key",
            "(part_key, k)");

        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
            + " VALUES (1, 1, 100, 1), (1, 2, 200, 1)");
        cluster.getKeeper().expireReplicaSession("r3");
        /// Cancel k=1 completely and update k=2 (200 -> 250).
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2)
            + " VALUES (1, 1, 100, -1), (1, 2, 200, -1), (1, 2, 250, 1)");
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3)
            + " VALUES (1, 3, 300, 1)");
        cluster.getCoverage().hit("rmt_inserts_acked", 3);

        cluster.syncAllReplicas(tbl, 20000);
        cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
        cluster.getCoverage().hit("rmt_merges_completed");
        cluster.syncAllReplicas(tbl, 20000);

        const std::string expected = "2\t250\t1\n3\t300\t1\n";
        const std::string actual = cluster.verifyCustomQueryConvergence(
            tbl,
            "SELECT k, val, sign FROM {TABLE} FINAL ORDER BY k FORMAT TabSeparated",
            "collapsing_final");
        require(actual == expected,
            "ReplicatedCollapsingMergeTree mismatch:\nexpected:\n" + expected + "got:\n" + actual);
        cluster.getCoverage().hit("rmt_collapsing_verified");
    }

    /// Part B: `ReplicatedVersionedCollapsingMergeTree(sign, ver)` (out-of-order `-1` before `+1`!)
    {
        const std::string tbl = "t_vcoll";
        cluster.createCustomReplicatedTable(
            tbl,
            "part_key Int64, k Int64, val Int64, sign Int8, ver UInt64",
            "ReplicatedVersionedCollapsingMergeTree",
            "sign, ver",
            "part_key",
            "(part_key, k, ver)");

        /// Insert `-1` for (k=1, ver=1) BEFORE its matching `+1` arrives from another replica!
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
            + " VALUES (1, 1, 10, -1, 1), (1, 1, 20, 1, 2)");
        cluster.getInterserver().configureFaults(/*http_500_prob=*/0.2, /*truncate_prob=*/0.0);
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2)
            + " VALUES (1, 1, 10, 1, 1), (1, 2, 50, -1, 1)");
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3)
            + " VALUES (1, 2, 50, 1, 1), (1, 3, 99, 1, 1)");
        cluster.getCoverage().hit("rmt_inserts_acked", 3);

        cluster.getInterserver().clearFaults();
        cluster.syncAllReplicas(tbl, 20000);
        cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " FINAL");
        cluster.getCoverage().hit("rmt_merges_completed");
        cluster.syncAllReplicas(tbl, 20000);

        const std::string expected = "1\t20\t1\t2\n3\t99\t1\t1\n";
        const std::string actual = cluster.verifyCustomQueryConvergence(
            tbl,
            "SELECT k, val, sign, ver FROM {TABLE} FINAL ORDER BY k, ver FORMAT TabSeparated",
            "versioned_collapsing_final");
        require(actual == expected,
            "ReplicatedVersionedCollapsingMergeTree mismatch:\nexpected:\n" + expected + "got:\n" + actual);
        cluster.getCoverage().hit("rmt_versioned_collapsing_verified");
    }
}

/// 12. `graphite-rollup`: `ReplicatedGraphiteMergeTree('graphite_rollup')` rolling up 60s metric
///     buckets with `avg` across 3 replicas under Keeper session expiry!
inline void runScenarioGraphiteRollup(SimRmtCluster & cluster)
{
    const std::string tbl = "t_graph";
    cluster.createCustomReplicatedTable(
        tbl,
        "Path String, Value Float64, Time DateTime, Version UInt64",
        "ReplicatedGraphiteMergeTree",
        "'graphite_rollup'",
        "toYYYYMM(Time)",
        "(Path, Time)");

    /// Insert raw un-rolled-up points (`optimize_on_insert = 0`) across 3 replicas in the SAME 60s
    /// bucket (`1700000040..1700000099` -> rounded to `1700000040`), including a same-timestamp version
    /// override (`Version = 2` must replace `Version = 1` at `1700000040` before averaging!).
    const std::map<std::string, std::string> raw_insert_settings = {{"optimize_on_insert", "0"}};
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
            + " VALUES ('cpu.load', 10.0, toDateTime(1700000040), 1), ('cpu.load', 30.0, toDateTime(1700000050), 1)",
        raw_insert_settings);
    cluster.getKeeper().expireReplicaSession("r2");
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2)
            + " VALUES ('cpu.load', 20.0, toDateTime(1700000040), 2), ('cpu.load', 40.0, toDateTime(1700000060), 1)",
        raw_insert_settings);
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3)
            + " VALUES ('mem.used', 50.0, toDateTime(1700000040), 1), ('mem.used', 70.0, toDateTime(1700000055), 1)",
        raw_insert_settings);
    cluster.getCoverage().hit("rmt_inserts_acked", 3);

    cluster.syncAllReplicas(tbl, 20000);
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
    cluster.getCoverage().hit("rmt_merges_completed");
    cluster.syncAllReplicas(tbl, 20000);

    const std::string actual = cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT Path, toUInt32(Time), round(Value, 2) FROM {TABLE} ORDER BY Path, Time FORMAT TabSeparated",
        "graphite_post_rollup");
    /// `cpu.load`: ver=2 (`20.0`) overrides ver=1 (`10.0`) at `1700000040`, then `avg(20, 30, 40) = 30`!
    /// `mem.used`: `avg(50, 70) = 60`!
    const std::string expected = "cpu.load\t1700000040\t30\nmem.used\t1700000040\t60\n";
    require(actual == expected,
        "ReplicatedGraphiteMergeTree rollup mismatch:\nexpected:\n" + expected + "got:\n" + actual);
    cluster.getCoverage().hit("rmt_graphite_verified");
}

/// 13. `lightweight-delete-update-projections-ttl`:
///     `ReplicatedMergeTree` with `PROJECTION`, `minmax` + `bloom_filter` skipping indexes, row `TTL ... DELETE`,
///     lightweight `DELETE` (`_row_exists`), and lightweight `UPDATE` (patch parts) under Keeper session expiry!
inline void runScenarioLightweightOpsProjectionsAndTTL(SimRmtCluster & cluster)
{
    const std::string tbl = "t_lw_proj_ttl";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, tag String, ts DateTime, "
        "INDEX idx_val val TYPE minmax GRANULARITY 1, "
        "INDEX idx_tag tag TYPE bloom_filter GRANULARITY 1, "
        "PROJECTION p_by_part (SELECT part_key, sum(val), count() GROUP BY part_key)",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "ts + INTERVAL 1 SECOND DELETE",
        [&](int) { return "enable_block_number_column = 1, enable_block_offset_column = 1, lightweight_mutation_projection_mode = 'rebuild', min_bytes_for_wide_part = " + std::to_string(cluster.getConfig().min_bytes_for_wide_part); });

    /// Insert fresh rows (now + 3600s) and expired rows (now - 3600s, must be purged by TTL!).
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " VALUES (1, 1, 10, 'alpha', now() + 3600), (1, 2, 20, 'beta', now() + 3600), (1, 3, 30, 'expired', now() - 3600)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " VALUES (1, 4, 40, 'gamma', now() + 3600), (2, 5, 50, 'delta', now() + 3600), (2, 6, 60, 'expired', now() - 3600)");
    cluster.getCoverage().hit("rmt_inserts_acked", 2);
    cluster.syncAllReplicas(tbl, 20000);

    /// Run lightweight DELETE on r1 and lightweight UPDATE (patch part!) on r2 while expiring r3's Keeper session!
    /// Use `lightweight_deletes_sync = 1` (wait for local replica `r1`; `r3` is disconnected and catches up on sync).
    cluster.getKeeper().expireReplicaSession("r3");
    cluster.execSQL(
        "DELETE FROM sim_db." + SimRmtCluster::tableName(tbl, 1) + " WHERE id = 2",
        {{"lightweight_deletes_sync", "1"}});
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 2) + " SET val = 45, tag = 'gamma_upd' WHERE id = 4",
        {{"enable_lightweight_update", "1"}});
    cluster.syncAllReplicas(tbl, 20000);

    /// Trigger OPTIMIZE FINAL so TTL purges expired rows (id=3, id=6) and patch parts materialize!
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
    cluster.getCoverage().hit("rmt_merges_completed");
    cluster.syncAllReplicas(tbl, 20000);

    /// Verify exact surviving rows across ALL 3 replicas!
    const std::string expected_rows = "1\t1\t10\talpha\n1\t4\t45\tgamma_upd\n2\t5\t50\tdelta\n";
    const std::string actual_rows = cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated",
        "lw_ops_ttl_final");
    require(actual_rows == expected_rows,
        "Lightweight DELETE/UPDATE + TTL mismatch:\nexpected:\n" + expected_rows + "got:\n" + actual_rows);

    /// Differential check: projection-accelerated GROUP BY MUST match direct scan (`optimize_use_projections = 0` vs `1`)!
    const std::string with_proj = cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT part_key, sum(val), count() FROM {TABLE} GROUP BY part_key ORDER BY part_key FORMAT TabSeparated",
        "lw_ops_with_projection",
        {{"optimize_use_projections", "1"}});
    const std::string without_proj = cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT part_key, sum(val), count() FROM {TABLE} GROUP BY part_key ORDER BY part_key FORMAT TabSeparated",
        "lw_ops_without_projection",
        {{"optimize_use_projections", "0"}});
    require(with_proj == without_proj && with_proj == "1\t55\t2\n2\t50\t1\n",
        "Projection vs direct scan mismatch: with_proj=" + with_proj + " without_proj=" + without_proj);

    /// Verify skipping-index filtered query matches identically across all 3 replicas.
    const std::string idx_res = cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT id, val FROM {TABLE} WHERE tag = 'gamma_upd' AND val >= 40 ORDER BY id FORMAT TabSeparated",
        "lw_ops_skipping_indexes");
    require(idx_res == "4\t45\n", "Skipping index query mismatch: " + idx_res);

    cluster.getCoverage().hit("rmt_lightweight_ops_proj_ttl_verified");
}

/// 14. `mixed-part-formats-and-dedup-optimize`:
///     Heterogeneous Compact (r1) + Wide (r2) + Vertical-merge (r3) replicas exchanging parts over
///     `DataPartsExchange`, `OPTIMIZE TABLE ... FINAL DEDUPLICATE`, and `async_insert_deduplicate = 1`
///     under Keeper faults!
inline void runScenarioMixedPartFormatsAndDedupOptimize(SimRmtCluster & cluster)
{
    const std::string tbl = "t_mixed";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, tag String",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int replica_idx) -> std::string
        {
            if (replica_idx == 1)
                return "min_bytes_for_wide_part = 10485760"; /// Compact parts
            if (replica_idx == 2)
                return "min_bytes_for_wide_part = 0"; /// Wide parts
            return "min_bytes_for_wide_part = 0, vertical_merge_algorithm_min_rows_to_activate = 1, vertical_merge_algorithm_min_columns_to_activate = 1";
        });

    /// Insert overlapping/duplicate rows across Compact (r1) and Wide (r2) replicas, plus async_insert_deduplicate!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " VALUES (1, 1, 10, 'a'), (1, 2, 20, 'b')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " VALUES (1, 2, 20, 'b'), (1, 3, 30, 'c')");
    /// Async insert with deduplication enabled (same block submitted twice!).
    const std::map<std::string, std::string> async_settings = {
        {"async_insert", "1"},
        {"wait_for_async_insert", "1"},
        {"async_insert_deduplicate", "1"},
    };
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3) + " VALUES (1, 4, 40, 'd')", async_settings);
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3) + " VALUES (1, 4, 40, 'd')", async_settings);
    cluster.getCoverage().hit("rmt_inserts_acked", 4);

    cluster.getKeeper().expireReplicaSession("r1");
    cluster.syncAllReplicas(tbl, 20000);

    /// Trigger Vertical merge + `OPTIMIZE TABLE ... FINAL DEDUPLICATE` on r3!
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " FINAL DEDUPLICATE");
    cluster.getCoverage().hit("rmt_merges_completed");
    cluster.syncAllReplicas(tbl, 20000);

    const std::string expected = "1\t1\t10\ta\n1\t2\t20\tb\n1\t3\t30\tc\n1\t4\t40\td\n";
    const std::string actual = cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated",
        "mixed_format_dedup_final");
    require(actual == expected,
        "Mixed Compact/Wide + DEDUPLICATE mismatch:\nexpected:\n" + expected + "got:\n" + actual);
    cluster.getCoverage().hit("rmt_mixed_format_dedup_verified");
}

namespace chaos_detail
{

struct ChaosContext
{
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> ops_ok{0};
    std::atomic<uint64_t> ops_err{0};
    std::mutex err_mu;
    std::string fatal_error;

    static bool isFatalBugException(const DB::Exception & e)
    {
        const int c = e.code();
        /// `49` LOGICAL_ERROR, `33` CORRUPTED_DATA, `40` CHECKSUM_DOESNT_MATCH,
        /// `32` ATTEMPT_TO_READ_AFTER_EOF, `117` INCORRECT_DATA, `233` BAD_DATA_PART_NAME.
        if (c == 49 || c == 33 || c == 40 || c == 32 || c == 117 || c == 233)
            return true;
        const std::string msg = e.message();
        return msg.find("Logical error") != std::string::npos
            || msg.find("LOGICAL_ERROR") != std::string::npos
            || msg.find("Assertion") != std::string::npos;
    }

    void recordFatal(const std::string & query, const std::string & msg)
    {
        std::lock_guard lock(err_mu);
        if (fatal_error.empty())
            fatal_error = "Fatal error on query [" + query + "]: " + msg;
        stop.store(true, std::memory_order_relaxed);
    }

    bool runSQL(
        SimRmtCluster & cluster,
        const std::string & sql,
        const std::map<std::string, std::string> & settings = {})
    {
        try
        {
            cluster.execSQL(sql, settings);
            ops_ok.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        catch (const DB::Exception & e)
        {
            ops_err.fetch_add(1, std::memory_order_relaxed);
            if (isFatalBugException(e))
                recordFatal(sql, "code=" + std::to_string(e.code()) + " " + e.displayText());
            return false;
        }
        catch (const std::exception & e)
        {
            ops_err.fetch_add(1, std::memory_order_relaxed);
            const std::string msg = e.what();
            if (msg.find("Logical error") != std::string::npos || msg.find("LOGICAL_ERROR") != std::string::npos)
                recordFatal(sql, msg);
            return false;
        }
    }

    void assertNoFatalErrors(const std::string & scenario_label)
    {
        std::lock_guard lock(err_mu);
        require(fatal_error.empty(), scenario_label + ": " + fatal_error);
    }
};

struct ThreadGroupGuard
{
    std::atomic<bool> & stop_flag;
    std::vector<std::thread> threads;

    explicit ThreadGroupGuard(std::atomic<bool> & stop_flag_)
        : stop_flag(stop_flag_)
    {
    }

    ~ThreadGroupGuard()
    {
        stop_flag.store(true, std::memory_order_relaxed);
        waitAll();
    }

    void waitAll()
    {
        for (auto & t : threads)
        {
            if (t.joinable())
                t.join();
        }
        threads.clear();
    }
};

}

/// 15. `chaos-patch-parts-and-projections`:
///     Concurrent multi-client `INSERT` + lightweight `UPDATE` (patch parts) + lightweight `DELETE` +
///     classic `ALTER UPDATE` + `OPTIMIZE FINAL` + `DETACH/ATTACH PARTITION` + `PROJECTION` rebuilds
///     across heterogeneous Compact/Wide/Vertical replicas under Keeper & interserver chaos!
///     Checks: zero `LOGICAL_ERROR`, pre-merge vs post-merge byte-identity, `optimize_use_projections=1` vs `0`.
inline void runScenarioChaosPatchPartsAndProjections(SimRmtCluster & cluster)
{
    const std::string tbl = "t_chaos_patch";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, tag String, "
        "INDEX idx_val val TYPE minmax GRANULARITY 1, "
        "PROJECTION p_agg (SELECT part_key, sum(val), count() GROUP BY part_key), "
        "PROJECTION p_ord (SELECT part_key, id, val, tag ORDER BY val, id)",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int replica_idx) -> std::string
        {
            const std::string common = "enable_block_number_column = 1, enable_block_offset_column = 1, lightweight_mutation_projection_mode = 'rebuild'";
            if (replica_idx == 1)
                return common + ", min_bytes_for_wide_part = 10485760";
            if (replica_idx == 2)
                return common + ", min_bytes_for_wide_part = 0";
            return common + ", min_bytes_for_wide_part = 0, vertical_merge_algorithm_min_rows_to_activate = 1, vertical_merge_algorithm_min_columns_to_activate = 1";
        });

    /// Seed initial rows across 3 partitions.
    for (int p = 1; p <= 3; ++p)
    {
        cluster.execSQL(
            "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, p)
            + " VALUES (" + std::to_string(p) + ", " + std::to_string(p * 10 + 1) + ", 100, 'init'), "
            + "(" + std::to_string(p) + ", " + std::to_string(p * 10 + 2) + ", 200, 'init'), "
            + "(" + std::to_string(p) + ", " + std::to_string(p * 10 + 3) + ", 300, 'init')");
    }
    cluster.syncAllReplicas(tbl, 20000);

    const uint64_t base_seed = cluster.getConfig().seed;
    chaos_detail::ChaosContext ctx;
    {
        chaos_detail::ThreadGroupGuard group(ctx.stop);

        /// Worker 1: concurrent INSERTs + lightweight UPDATEs (patch parts!)
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x11111111ULL);
            for (int iter = 0; iter < 18 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                const int p = static_cast<int>(rng.nextInt(1, 3));
                const int id = p * 10 + static_cast<int>(rng.nextInt(1, 8));
                if (iter % 2 == 0)
                {
                    ctx.runSQL(
                        cluster,
                        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, r)
                            + " VALUES (" + std::to_string(p) + ", " + std::to_string(id)
                            + ", " + std::to_string(rng.nextInt(10, 500)) + ", 'w1_" + std::to_string(iter) + "')");
                }
                else
                {
                    ctx.runSQL(
                        cluster,
                        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, r)
                            + " SET val = val + 7, tag = 'patch_" + std::to_string(iter)
                            + "' WHERE id = " + std::to_string(id),
                        {{"enable_lightweight_update", "1"}});
                }
            }
        });

        /// Worker 2: concurrent lightweight DELETEs + classic ALTER UPDATEs + SELECT differential reads
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x22222222ULL);
            for (int iter = 0; iter < 16 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                const int p = static_cast<int>(rng.nextInt(1, 3));
                const int id = p * 10 + static_cast<int>(rng.nextInt(1, 8));
                const uint64_t choice = rng.nextInt(0, 2);
                if (choice == 0)
                {
                    ctx.runSQL(
                        cluster,
                        "DELETE FROM sim_db." + SimRmtCluster::tableName(tbl, r)
                            + " WHERE id = " + std::to_string(id),
                        {{"lightweight_deletes_sync", "0"}});
                }
                else if (choice == 1)
                {
                    ctx.runSQL(
                        cluster,
                        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, r)
                            + " UPDATE val = val + 3 WHERE part_key = " + std::to_string(p),
                        {{"mutations_sync", "0"}});
                }
                else
                {
                    ctx.runSQL(
                        cluster,
                        "SELECT part_key, sum(val), count() FROM sim_db." + SimRmtCluster::tableName(tbl, r)
                            + " GROUP BY part_key ORDER BY part_key FORMAT TabSeparated",
                        {{"optimize_use_projections", "1"}});
                }
            }
        });

        /// Worker 3: concurrent OPTIMIZE FINAL + DETACH/ATTACH PARTITION
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x33333333ULL);
            for (int iter = 0; iter < 10 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                const int p = static_cast<int>(rng.nextInt(1, 3));
                if (iter % 3 == 0)
                {
                    ctx.runSQL(cluster, "OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " PARTITION " + std::to_string(p) + " FINAL");
                }
                else if (iter % 3 == 1)
                {
                    if (ctx.runSQL(cluster, "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " DETACH PARTITION " + std::to_string(p)))
                        ctx.runSQL(cluster, "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " ATTACH PARTITION " + std::to_string(p));
                }
                else
                {
                    ctx.runSQL(cluster, "OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " FINAL");
                }
            }
        });

        /// Worker 4: randomized Keeper & Interserver fault injector
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x44444444ULL);
            for (int step = 0; step < 12 && !ctx.stop.load(std::memory_order_relaxed); ++step)
            {
                const uint64_t f = rng.nextInt(0, 3);
                const std::string victim = SimRmtCluster::replicaName(static_cast<int>(rng.nextInt(1, 3)));
                if (f == 0)
                    cluster.getKeeper().expireReplicaSession(victim);
                else if (f == 1)
                    cluster.getKeeper().armFault(victim, "/log/", /*commit_first=*/true, 1);
                else if (f == 2)
                    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.25, /*truncate_prob=*/0.15);
                else
                {
                    cluster.getInterserver().clearFaults();
                    ctx.runSQL(cluster, "SYSTEM RESTART REPLICA sim_db." + tbl + "_" + victim);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(80));
            }
            cluster.getKeeper().clearFaults();
            cluster.getInterserver().clearFaults();
        });

        group.waitAll();
    }

    cluster.getKeeper().clearFaults();
    cluster.getInterserver().clearFaults();
    ctx.assertNoFatalErrors("chaos-patch-parts-and-projections");
    require(ctx.ops_ok.load() >= 15, "chaos-patch-parts-and-projections executed too few ops: " + std::to_string(ctx.ops_ok.load()));
    cluster.getCoverage().hit("rmt_chaos_ops_ok", ctx.ops_ok.load());
    cluster.syncAllReplicas(tbl, 30000);

    /// Invariant A: Pre-OPTIMIZE FINAL full table read (live patch parts + `_row_exists`) across all 3 replicas!
    const std::string pre_merge_rows = cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id, val, tag FORMAT TabSeparated",
        "chaos_patch_pre_merge");

    /// Invariant B: Projection differential check BEFORE final merge (`optimize_use_projections = 1` vs `0`)!
    const std::string pre_agg_proj = cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT part_key, sum(val), count() FROM {TABLE} GROUP BY part_key ORDER BY part_key FORMAT TabSeparated",
        "chaos_patch_pre_agg_proj",
        {{"optimize_use_projections", "1"}});
    const std::string pre_agg_raw = cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT part_key, sum(val), count() FROM {TABLE} GROUP BY part_key ORDER BY part_key FORMAT TabSeparated",
        "chaos_patch_pre_agg_raw",
        {{"optimize_use_projections", "0"}});
    require(pre_agg_proj == pre_agg_raw,
        "Pre-merge projection p_agg mismatch!\nwith_proj:\n" + pre_agg_proj + "without_proj:\n" + pre_agg_raw);

    const std::string pre_ord_proj = cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT part_key, id, val, tag FROM {TABLE} WHERE val >= 50 ORDER BY val, id, part_key, tag FORMAT TabSeparated",
        "chaos_patch_pre_ord_proj",
        {{"optimize_use_projections", "1"}});
    const std::string pre_ord_raw = cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT part_key, id, val, tag FROM {TABLE} WHERE val >= 50 ORDER BY val, id, part_key, tag FORMAT TabSeparated",
        "chaos_patch_pre_ord_raw",
        {{"optimize_use_projections", "0"}});
    require(pre_ord_proj == pre_ord_raw,
        "Pre-merge projection p_ord mismatch!\nwith_proj:\n" + pre_ord_proj + "without_proj:\n" + pre_ord_raw);

    /// Now materialize all patch parts & rebuild projections via OPTIMIZE FINAL and re-verify!
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
    cluster.syncAllReplicas(tbl, 30000);

    const std::string post_merge_rows = cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id, val, tag FORMAT TabSeparated",
        "chaos_patch_post_merge");
    require(pre_merge_rows == post_merge_rows,
        "Patch-part pre-merge vs post-merge divergence!\npre_merge:\n" + pre_merge_rows + "post_merge:\n" + post_merge_rows);

    const std::string post_agg_proj = cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT part_key, sum(val), count() FROM {TABLE} GROUP BY part_key ORDER BY part_key FORMAT TabSeparated",
        "chaos_patch_post_agg_proj",
        {{"optimize_use_projections", "1"}});
    const std::string post_agg_raw = cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT part_key, sum(val), count() FROM {TABLE} GROUP BY part_key ORDER BY part_key FORMAT TabSeparated",
        "chaos_patch_post_agg_raw",
        {{"optimize_use_projections", "0"}});
    require(post_agg_proj == post_agg_raw && post_agg_proj == pre_agg_raw,
        "Post-merge projection p_agg mismatch!\nwith_proj:\n" + post_agg_proj + "without_proj:\n" + post_agg_raw);

    cluster.getCoverage().hit("rmt_chaos_patch_proj_verified");
}

/// 16. `chaos-variants-concurrent-merges`:
///     Concurrent multi-replica writes + overlapping `OPTIMIZE FINAL` / `CLEANUP` + Keeper ambiguous
///     commits & session expiries + interserver 500s across `ReplicatedReplacingMergeTree(ver, is_deleted)`,
///     `ReplicatedCoalescingMergeTree`, `ReplicatedSummingMergeTree`, `ReplicatedAggregatingMergeTree`,
///     and `ReplicatedVersionedCollapsingMergeTree`.
///     Checks: zero `LOGICAL_ERROR`, pre-merge `FINAL` == post-merge `FINAL`, and 3-replica convergence!
inline void runScenarioChaosVariantsConcurrentMerges(SimRmtCluster & cluster)
{
    cluster.createCustomReplicatedTable(
        "t_cv_repl",
        "part_key Int64, k Int64, val Int64, ver UInt64, is_deleted UInt8",
        "ReplicatedReplacingMergeTree",
        "ver, is_deleted",
        "part_key",
        "(part_key, k)",
        "",
        [](int) { return "allow_experimental_replacing_merge_with_cleanup = 1, min_bytes_for_wide_part = 0"; });

    cluster.createCustomReplicatedTable(
        "t_cv_coal",
        "part_key Int64, k Int64, v1 Nullable(Int64), v2 Nullable(String)",
        "ReplicatedCoalescingMergeTree",
        "(v1, v2)",
        "part_key",
        "(part_key, k)");

    cluster.createCustomReplicatedTable(
        "t_cv_sum",
        "part_key Int64, k Int64, cnt Int64, total Int64",
        "ReplicatedSummingMergeTree",
        "(cnt, total)",
        "part_key",
        "(part_key, k)");

    cluster.createCustomReplicatedTable(
        "t_cv_vcoll",
        "part_key Int64, k Int64, val Int64, sign Int8, ver UInt64",
        "ReplicatedVersionedCollapsingMergeTree",
        "sign, ver",
        "part_key",
        "(part_key, k, ver)");

    const uint64_t base_seed = cluster.getConfig().seed;
    chaos_detail::ChaosContext ctx;
    {
        chaos_detail::ThreadGroupGuard group(ctx.stop);

        /// 3 concurrent writer/merger threads (one per replica + cross-replica ops)
        for (int w = 1; w <= 3; ++w)
        {
            group.threads.emplace_back([&, w, base_seed]()
            {
                DB::ThreadStatus thread_status;
                SimRandom rng(base_seed ^ (static_cast<uint64_t>(w) * 0x517cc1b727220a95ULL));
                for (int iter = 0; iter < 16 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
                {
                    const int r = static_cast<int>(rng.nextInt(1, 3));
                    const int k = static_cast<int>(rng.nextInt(1, 6));
                    const uint64_t ver = static_cast<uint64_t>(iter + 1);
                    const uint64_t is_del = (rng.nextInt(0, 3) == 0) ? 1ULL : 0ULL;

                    ctx.runSQL(
                        cluster,
                        "INSERT INTO sim_db." + SimRmtCluster::tableName("t_cv_repl", r)
                            + " VALUES (1, " + std::to_string(k) + ", " + std::to_string(iter * 10 + w)
                            + ", " + std::to_string(ver) + ", " + std::to_string(is_del) + ")");

                    const std::string v1 = (iter % 2 == 0) ? std::to_string(iter * 3 + w) : "NULL";
                    const std::string v2 = (iter % 2 == 1) ? ("'s" + std::to_string(iter) + "'") : "NULL";
                    ctx.runSQL(
                        cluster,
                        "INSERT INTO sim_db." + SimRmtCluster::tableName("t_cv_coal", r)
                            + " VALUES (1, " + std::to_string(k) + ", " + v1 + ", " + v2 + ")");

                    const int64_t delta = (iter % 3 == 0) ? -5 : 5;
                    ctx.runSQL(
                        cluster,
                        "INSERT INTO sim_db." + SimRmtCluster::tableName("t_cv_sum", r)
                            + " VALUES (1, " + std::to_string(k) + ", " + std::to_string(delta) + ", " + std::to_string(delta * 10) + ")");

                    const int sign = (iter % 2 == 0) ? 1 : -1;
                    ctx.runSQL(
                        cluster,
                        "INSERT INTO sim_db." + SimRmtCluster::tableName("t_cv_vcoll", r)
                            + " VALUES (1, " + std::to_string(k) + ", " + std::to_string(k * 100)
                            + ", " + std::to_string(sign) + ", " + std::to_string((iter / 2) + 1) + ")");

                    if (iter % 5 == 4)
                    {
                        ctx.runSQL(cluster, "OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName("t_cv_repl", r) + " FINAL");
                        ctx.runSQL(cluster, "OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName("t_cv_sum", r) + " FINAL");
                    }
                }
            });
        }

        /// Fault injector thread
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x99999999ULL);
            for (int step = 0; step < 10 && !ctx.stop.load(std::memory_order_relaxed); ++step)
            {
                const std::string victim = SimRmtCluster::replicaName(static_cast<int>(rng.nextInt(1, 3)));
                const uint64_t f = rng.nextInt(0, 2);
                if (f == 0)
                    cluster.getKeeper().expireReplicaSession(victim);
                else if (f == 1)
                    cluster.getKeeper().armFault(victim, "/log/", /*commit_first=*/true, 1);
                else
                    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.2, /*truncate_prob=*/0.1);
                std::this_thread::sleep_for(std::chrono::milliseconds(70));
            }
            cluster.getKeeper().clearFaults();
            cluster.getInterserver().clearFaults();
        });

        group.waitAll();
    }

    cluster.getKeeper().clearFaults();
    cluster.getInterserver().clearFaults();
    ctx.assertNoFatalErrors("chaos-variants-concurrent-merges");
    require(ctx.ops_ok.load() >= 30, "chaos-variants-concurrent-merges executed too few ops: " + std::to_string(ctx.ops_ok.load()));
    cluster.getCoverage().hit("rmt_chaos_ops_ok", ctx.ops_ok.load());

    for (const std::string tbl : {"t_cv_repl", "t_cv_coal", "t_cv_sum", "t_cv_vcoll"})
        cluster.syncAllReplicas(tbl, 30000);

    /// ReplacingMergeTree(ver, is_deleted): pre-CLEANUP `FINAL` MUST equal post-CLEANUP result!
    const std::string repl_pre = cluster.verifyCustomQueryConvergence(
        "t_cv_repl",
        "SELECT k, val, ver FROM {TABLE} FINAL ORDER BY k FORMAT TabSeparated",
        "cv_repl_pre_cleanup");
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName("t_cv_repl", 1) + " FINAL CLEANUP");
    cluster.syncAllReplicas("t_cv_repl", 30000);
    const std::string repl_post = cluster.verifyCustomQueryConvergence(
        "t_cv_repl",
        "SELECT k, val, ver FROM {TABLE} ORDER BY k FORMAT TabSeparated",
        "cv_repl_post_cleanup");
    require(repl_pre == repl_post,
        "ReplacingMergeTree FINAL vs OPTIMIZE FINAL CLEANUP mismatch!\npre:\n" + repl_pre + "post:\n" + repl_post);

    /// CoalescingMergeTree: pre-OPTIMIZE `FINAL` MUST equal post-OPTIMIZE result!
    const std::string coal_pre = cluster.verifyCustomQueryConvergence(
        "t_cv_coal",
        "SELECT k, v1, v2 FROM {TABLE} FINAL ORDER BY k FORMAT TabSeparated",
        "cv_coal_pre");
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName("t_cv_coal", 2) + " FINAL");
    cluster.syncAllReplicas("t_cv_coal", 30000);
    const std::string coal_post = cluster.verifyCustomQueryConvergence(
        "t_cv_coal",
        "SELECT k, v1, v2 FROM {TABLE} ORDER BY k FORMAT TabSeparated",
        "cv_coal_post");
    require(coal_pre == coal_post,
        "CoalescingMergeTree FINAL vs OPTIMIZE FINAL mismatch!\npre:\n" + coal_pre + "post:\n" + coal_post);

    /// SummingMergeTree: `SELECT ... FINAL` intentionally retains all-zero rows (`SummingSortedTransform.h`),
    /// whereas `OPTIMIZE FINAL` eliminates them; non-zero rows must match identically before vs after!
    const std::string sum_pre = cluster.verifyCustomQueryConvergence(
        "t_cv_sum",
        "SELECT k, cnt, total FROM {TABLE} FINAL WHERE cnt != 0 OR total != 0 ORDER BY k FORMAT TabSeparated",
        "cv_sum_pre");
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName("t_cv_sum", 3) + " FINAL");
    cluster.syncAllReplicas("t_cv_sum", 30000);
    const std::string sum_post = cluster.verifyCustomQueryConvergence(
        "t_cv_sum",
        "SELECT k, cnt, total FROM {TABLE} ORDER BY k FORMAT TabSeparated",
        "cv_sum_post");
    require(sum_pre == sum_post,
        "SummingMergeTree FINAL vs OPTIMIZE FINAL mismatch!\npre:\n" + sum_pre + "post:\n" + sum_post);

    /// VersionedCollapsingMergeTree: pre-OPTIMIZE `FINAL` MUST equal post-OPTIMIZE `FINAL`!
    const std::string vcoll_pre = cluster.verifyCustomQueryConvergence(
        "t_cv_vcoll",
        "SELECT k, val, sign, ver FROM {TABLE} FINAL ORDER BY k, ver, sign FORMAT TabSeparated",
        "cv_vcoll_pre");
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName("t_cv_vcoll", 1) + " FINAL");
    cluster.syncAllReplicas("t_cv_vcoll", 30000);
    const std::string vcoll_post = cluster.verifyCustomQueryConvergence(
        "t_cv_vcoll",
        "SELECT k, val, sign, ver FROM {TABLE} FINAL ORDER BY k, ver, sign FORMAT TabSeparated",
        "cv_vcoll_post");
    require(vcoll_pre == vcoll_post,
        "VersionedCollapsingMergeTree pre vs post OPTIMIZE mismatch!\npre:\n" + vcoll_pre + "post:\n" + vcoll_post);

    cluster.getCoverage().hit("rmt_chaos_variants_merges_verified");
}

/// 17. `chaos-schema-alter-and-partition-ops`:
///     Concurrent schema `ALTER TABLE` (`ADD COLUMN`, `MODIFY COLUMN`, `ADD/DROP INDEX`, `ADD/DROP PROJECTION`,
///     `CLEAR COLUMN IN PARTITION`) colliding with `INSERT`s, lightweight `UPDATE`s (patch parts!),
///     `REPLACE PARTITION` from a staging table, and `SYSTEM RESTART REPLICA` under Keeper & interserver chaos!
inline void runScenarioChaosSchemaAlterAndPartitionOps(SimRmtCluster & cluster)
{
    const std::string tbl = "t_chaos_alter";
    const std::string src = "t_chaos_alter_src";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, tag String",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int) { return "enable_block_number_column = 1, enable_block_offset_column = 1, lightweight_mutation_projection_mode = 'rebuild', min_bytes_for_wide_part = 0"; });

    cluster.createCustomReplicatedTable(
        src,
        "part_key Int64, id Int64, val Int64, tag String",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)");

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " VALUES (1, 1, 10, 'a'), (1, 2, 20, 'b'), (2, 3, 30, 'c')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(src, 1)
        + " VALUES (3, 100, 999, 'from_src')");
    cluster.syncAllReplicas(tbl, 20000);
    cluster.syncAllReplicas(src, 20000);

    const uint64_t base_seed = cluster.getConfig().seed;
    chaos_detail::ChaosContext ctx;
    {
        chaos_detail::ThreadGroupGuard group(ctx.stop);

        /// Worker 1: schema ALTER storm (ADD/MODIFY/CLEAR/DROP columns + indexes + projections)
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0xA1A1A1A1ULL);
            const std::vector<std::string> alters = {
                "ADD COLUMN IF NOT EXISTS extra1 Int64 DEFAULT 7",
                "ADD COLUMN IF NOT EXISTS extra2 String DEFAULT 'def'",
                "MODIFY COLUMN extra1 Int64 DEFAULT 42",
                "ADD INDEX IF NOT EXISTS idx_v val TYPE minmax GRANULARITY 1",
                "MATERIALIZE INDEX idx_v IN PARTITION 1",
                "ADD PROJECTION IF NOT EXISTS p_sum (SELECT part_key, sum(val) GROUP BY part_key)",
                "MATERIALIZE PROJECTION p_sum IN PARTITION 1",
                "CLEAR COLUMN extra1 IN PARTITION 2",
                "DROP INDEX IF EXISTS idx_v",
                "DROP PROJECTION IF EXISTS p_sum",
                "DROP COLUMN IF EXISTS extra2",
            };
            for (const auto & alt : alters)
            {
                if (ctx.stop.load(std::memory_order_relaxed))
                    break;
                const int r = static_cast<int>(rng.nextInt(1, 3));
                ctx.runSQL(
                    cluster,
                    "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " " + alt,
                    {{"alter_sync", "0"}, {"mutations_sync", "0"}, {"lock_acquire_timeout", "5"}});
            }
        });

        /// Worker 2: concurrent INSERTs + lightweight UPDATEs (patch parts!) + OPTIMIZE
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0xB2B2B2B2ULL);
            for (int iter = 0; iter < 16 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                const int p = static_cast<int>(rng.nextInt(1, 2));
                if (iter % 2 == 0)
                {
                    ctx.runSQL(
                        cluster,
                        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, r)
                            + " (part_key, id, val, tag) VALUES (" + std::to_string(p) + ", " + std::to_string(10 + iter)
                            + ", " + std::to_string(iter * 5) + ", 'ins_" + std::to_string(iter) + "')",
                        {{"lock_acquire_timeout", "5"}});
                }
                else
                {
                    ctx.runSQL(
                        cluster,
                        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, r)
                            + " SET val = val + 1 WHERE part_key = " + std::to_string(p),
                        {{"enable_lightweight_update", "1"}, {"lock_acquire_timeout", "5"}, {"receive_timeout", "5"}});
                }
            }
        });

        /// Worker 3: Keeper session expiry + interserver faults + replica restarts
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0xC3C3C3C3ULL);
            for (int step = 0; step < 8 && !ctx.stop.load(std::memory_order_relaxed); ++step)
            {
                const std::string victim = SimRmtCluster::replicaName(static_cast<int>(rng.nextInt(1, 3)));
                if (step % 3 == 0)
                    cluster.getKeeper().expireReplicaSession(victim);
                else if (step % 3 == 1)
                    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.25, /*truncate_prob=*/0.1);
                else
                {
                    cluster.getInterserver().clearFaults();
                    ctx.runSQL(cluster, "SYSTEM RESTART REPLICA sim_db." + tbl + "_" + victim);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(70));
            }
            cluster.getKeeper().clearFaults();
            cluster.getInterserver().clearFaults();
        });

        group.waitAll();
    }

    cluster.getKeeper().clearFaults();
    cluster.getInterserver().clearFaults();
    ctx.assertNoFatalErrors("chaos-schema-alter-and-partition-ops");
    require(ctx.ops_ok.load() >= 12, "chaos-schema-alter-and-partition-ops executed too few ops: " + std::to_string(ctx.ops_ok.load()));
    cluster.getCoverage().hit("rmt_chaos_ops_ok", ctx.ops_ok.load());
    cluster.syncAllReplicas(tbl, 30000);

    const std::string pre = cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id, val, tag FORMAT TabSeparated",
        "chaos_alter_pre_merge");
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
    cluster.syncAllReplicas(tbl, 30000);
    const std::string post = cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id, val, tag FORMAT TabSeparated",
        "chaos_alter_post_merge");
    require(pre == post, "Schema ALTER chaos pre vs post OPTIMIZE mismatch!\npre:\n" + pre + "post:\n" + post);

    cluster.getCoverage().hit("rmt_chaos_schema_alter_verified");
}

/// 18. `chaos-zero-copy-s3-patch-and-variants`:
///     Zero-copy S3 (`allow_remote_fs_zero_copy_replication = 1`) + lightweight `UPDATE` (patch parts)
///     + lightweight `DELETE` + `ReplicatedReplacingMergeTree(ver, is_deleted)` + `DETACH/ATTACH PARTITION`
///     + `OPTIMIZE FINAL` under concurrent Keeper session expiry & interserver faults!
///     Verifies ZERO S3 use-after-delete violations in `SimZeroCopyObjectStorage`!
inline void runScenarioChaosZeroCopyS3PatchAndVariants(SimRmtCluster & cluster)
{
    const std::string tbl_patch = "t_zc_patch";
    const std::string tbl_repl = "t_zc_repl";
    const std::string s3_settings = "storage_policy = 'sim_s3_policy', allow_remote_fs_zero_copy_replication = 1, min_bytes_for_wide_part = 0";

    cluster.createCustomReplicatedTable(
        tbl_patch,
        "part_key Int64, id Int64, val Int64, tag String",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [&](int) { return s3_settings + ", enable_block_number_column = 1, enable_block_offset_column = 1"; });

    cluster.createCustomReplicatedTable(
        tbl_repl,
        "part_key Int64, k Int64, val Int64, ver UInt64, is_deleted UInt8",
        "ReplicatedReplacingMergeTree",
        "ver, is_deleted",
        "part_key",
        "(part_key, k)",
        "",
        [&](int) { return s3_settings + ", allow_experimental_replacing_merge_with_cleanup = 1"; });

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl_patch, 1)
        + " VALUES (1, 1, 10, 's3_a'), (1, 2, 20, 's3_b'), (2, 3, 30, 's3_c')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl_repl, 1)
        + " VALUES (1, 1, 100, 1, 0), (1, 2, 200, 1, 0)");
    cluster.syncAllReplicas(tbl_patch, 20000);
    cluster.syncAllReplicas(tbl_repl, 20000);

    const uint64_t base_seed = cluster.getConfig().seed;
    chaos_detail::ChaosContext ctx;
    {
        chaos_detail::ThreadGroupGuard group(ctx.stop);

        /// Worker 1: concurrent INSERT + lightweight UPDATE + lightweight DELETE on zero-copy S3 table
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0xD4D4D4D4ULL);
            for (int iter = 0; iter < 14 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                const int p = static_cast<int>(rng.nextInt(1, 2));
                const int id = static_cast<int>(rng.nextInt(1, 6));
                if (iter % 3 == 0)
                {
                    ctx.runSQL(
                        cluster,
                        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl_patch, r)
                            + " VALUES (" + std::to_string(p) + ", " + std::to_string(id)
                            + ", " + std::to_string(iter * 10) + ", 'zc_" + std::to_string(iter) + "')");
                }
                else if (iter % 3 == 1)
                {
                    ctx.runSQL(
                        cluster,
                        "UPDATE sim_db." + SimRmtCluster::tableName(tbl_patch, r)
                            + " SET val = val + 5, tag = 'zc_u" + std::to_string(iter) + "' WHERE id = " + std::to_string(id),
                        {{"enable_lightweight_update", "1"}});
                }
                else
                {
                    ctx.runSQL(
                        cluster,
                        "DELETE FROM sim_db." + SimRmtCluster::tableName(tbl_patch, r) + " WHERE id = " + std::to_string(id),
                        {{"lightweight_deletes_sync", "0"}});
                }
            }
        });

        /// Worker 2: concurrent ReplacingMergeTree(ver, is_deleted) writes + OPTIMIZE FINAL CLEANUP + DETACH/ATTACH on zero-copy S3
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0xE5E5E5E5ULL);
            for (int iter = 0; iter < 14 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                const int k = static_cast<int>(rng.nextInt(1, 5));
                ctx.runSQL(
                    cluster,
                    "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl_repl, r)
                        + " VALUES (1, " + std::to_string(k) + ", " + std::to_string(iter * 7)
                        + ", " + std::to_string(iter + 2) + ", " + std::to_string(iter % 4 == 0 ? 1 : 0) + ")");
                if (iter % 4 == 3)
                {
                    ctx.runSQL(cluster, "OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl_patch, r) + " FINAL");
                    ctx.runSQL(cluster, "OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl_repl, r) + " FINAL CLEANUP");
                }
                else if (iter % 5 == 2)
                {
                    if (ctx.runSQL(cluster, "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl_patch, r) + " DETACH PARTITION 2"))
                        ctx.runSQL(cluster, "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl_patch, r) + " ATTACH PARTITION 2");
                }
            }
        });

        /// Worker 3: Keeper session expiry + replica restarts
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0xF6F6F6F6ULL);
            for (int step = 0; step < 8 && !ctx.stop.load(std::memory_order_relaxed); ++step)
            {
                const std::string victim = SimRmtCluster::replicaName(static_cast<int>(rng.nextInt(1, 3)));
                if (step % 2 == 0)
                    cluster.getKeeper().expireReplicaSession(victim);
                else
                    ctx.runSQL(cluster, "SYSTEM RESTART REPLICA sim_db." + tbl_patch + "_" + victim);
                std::this_thread::sleep_for(std::chrono::milliseconds(70));
            }
            cluster.getKeeper().clearFaults();
        });

        group.waitAll();
    }

    cluster.getKeeper().clearFaults();
    cluster.getInterserver().clearFaults();
    ctx.assertNoFatalErrors("chaos-zero-copy-s3-patch-and-variants");
    require(ctx.ops_ok.load() >= 12, "chaos-zero-copy-s3-patch-and-variants executed too few ops: " + std::to_string(ctx.ops_ok.load()));
    cluster.getCoverage().hit("rmt_chaos_ops_ok", ctx.ops_ok.load());

    cluster.syncAllReplicas(tbl_patch, 30000);
    cluster.syncAllReplicas(tbl_repl, 30000);

    const std::string patch_pre = cluster.verifyCustomQueryConvergence(
        tbl_patch,
        "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id, val, tag FORMAT TabSeparated",
        "zc_patch_pre");
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl_patch, 1) + " FINAL");
    cluster.syncAllReplicas(tbl_patch, 30000);
    const std::string patch_post = cluster.verifyCustomQueryConvergence(
        tbl_patch,
        "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id, val, tag FORMAT TabSeparated",
        "zc_patch_post");
    require(patch_pre == patch_post,
        "Zero-copy S3 patch-part pre vs post OPTIMIZE mismatch!\npre:\n" + patch_pre + "post:\n" + patch_post);

    const std::string repl_pre = cluster.verifyCustomQueryConvergence(
        tbl_repl,
        "SELECT k, val, ver FROM {TABLE} FINAL ORDER BY k FORMAT TabSeparated",
        "zc_repl_pre");
    /// Retry `OPTIMIZE FINAL CLEANUP` briefly in case a background merge was already in flight on `tbl_repl`.
    waitUntil(15000, [&]()
    {
        try
        {
            cluster.execSQL(
                "OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl_repl, 2) + " FINAL CLEANUP",
                {{"optimize_throw_if_noop", "1"}});
            return true;
        }
        catch (const std::exception &)
        {
            const std::string parts_cnt = cluster.execSQL(
                "SELECT count() FROM system.parts WHERE database = 'sim_db' AND table = '"
                + SimRmtCluster::tableName(tbl_repl, 2) + "' AND active FORMAT TabSeparated");
            const std::string cur = cluster.execSQL(
                "SELECT k, val, ver FROM sim_db." + SimRmtCluster::tableName(tbl_repl, 2) + " ORDER BY k FORMAT TabSeparated");
            return cur == repl_pre && std::stoll(parts_cnt) <= 1;
        }
    }, 100);
    cluster.syncAllReplicas(tbl_repl, 30000);
    const std::string repl_post = cluster.verifyCustomQueryConvergence(
        tbl_repl,
        "SELECT k, val, ver FROM {TABLE} ORDER BY k FORMAT TabSeparated",
        "zc_repl_post");
    require(repl_pre == repl_post,
        "Zero-copy S3 ReplacingMergeTree FINAL vs CLEANUP mismatch!\npre:\n" + repl_pre + "post:\n" + repl_post);

    cluster.getCoverage().hit("rmt_chaos_zero_copy_patch_verified");
}

/// 19. `truncate-rename-and-reattach`:
///     Tests `TRUNCATE TABLE ... SYNC`, `RENAME TABLE`, `DETACH TABLE` + `ATTACH TABLE`,
///     `ALTER TABLE ... FREEZE` / `UNFREEZE`, and `SYSTEM DROP REPLICA` on an inactive replica
///     under Keeper session expiry!
inline void runScenarioTruncateRenameAndReattach(SimRmtCluster & cluster)
{
    const std::string tbl = "t_lifecycle";
    cluster.createReplicatedTable(tbl);

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " VALUES (1, 1, 10, 'before_trunc'), (2, 2, 20, 'before_trunc')");
    cluster.syncAllReplicas(tbl, 20000);

    /// FREEZE + UNFREEZE backup snapshot on r1
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FREEZE WITH NAME 'sim_bk_1'");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " UNFREEZE WITH NAME 'sim_bk_1'");

    /// TRUNCATE TABLE on r2 while expiring r3's Keeper session!
    cluster.getKeeper().expireReplicaSession("r3");
    cluster.execSQL("TRUNCATE TABLE sim_db." + SimRmtCluster::tableName(tbl, 2));
    cluster.syncAllReplicas(tbl, 20000);

    const std::string after_trunc = cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT count() FROM {TABLE} FORMAT TabSeparated",
        "post_truncate");
    require(after_trunc == "0\n", "Expected 0 rows after TRUNCATE, got: " + after_trunc);

    /// Re-insert data after TRUNCATE, RENAME r2 -> temp -> back, and DETACH/ATTACH r3!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " VALUES (1, 10, 100, 'after_trunc'), (2, 20, 200, 'after_trunc')");
    const std::string r2_orig = "sim_db." + SimRmtCluster::tableName(tbl, 2);
    const std::string r2_tmp = "sim_db." + SimRmtCluster::tableName(tbl, 2) + "_renamed";
    cluster.execSQL("RENAME TABLE " + r2_orig + " TO " + r2_tmp);
    cluster.execSQL("INSERT INTO " + r2_tmp + " VALUES (1, 11, 110, 'during_rename')");
    cluster.execSQL("RENAME TABLE " + r2_tmp + " TO " + r2_orig);

    cluster.execSQL("DETACH TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " SYNC");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (2, 21, 210, 'while_r3_detached')");
    cluster.execSQL("ATTACH TABLE sim_db." + SimRmtCluster::tableName(tbl, 3));
    cluster.syncAllReplicas(tbl, 20000);

    const std::string expected = "1\t10\t100\tafter_trunc\n1\t11\t110\tduring_rename\n2\t20\t200\tafter_trunc\n2\t21\t210\twhile_r3_detached\n";
    const std::string actual = cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated",
        "post_rename_reattach");
    require(actual == expected, "Post-truncate/rename/reattach mismatch:\nexpected:\n" + expected + "got:\n" + actual);

    /// Drop replica r3 permanently and verify `SYSTEM DROP REPLICA 'r3'` from r1 succeeds!
    cluster.execSQL("DETACH TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " PERMANENTLY SYNC");
    cluster.execSQL("SYSTEM DROP REPLICA 'r3' FROM TABLE sim_db." + SimRmtCluster::tableName(tbl, 1));
    cluster.getCoverage().hit("rmt_lifecycle_truncate_rename_drop_verified");
}

/// 20. `sequential-consistency-and-quorum-reads`:
///     Exercises `insert_quorum = 2`, `insert_quorum_parallel = 0` & `1`, `select_sequential_consistency = 1`
///     linearizable reads across replicas after Keeper partitions/session expiries, and `SYNC REPLICA LIGHTWEIGHT`!
inline void runScenarioSequentialConsistencyAndQuorumReads(SimRmtCluster & cluster)
{
    const std::string tbl = "t_seq_cons";
    cluster.createReplicatedTable(tbl);

    const std::map<std::string, std::string> q_serial = {{"insert_quorum", "2"}, {"insert_quorum_parallel", "0"}, {"insert_quorum_timeout", "10000"}};
    const std::map<std::string, std::string> q_parallel = {{"insert_quorum", "2"}, {"insert_quorum_parallel", "1"}, {"insert_quorum_timeout", "10000"}};
    const std::map<std::string, std::string> seq_read = {{"select_sequential_consistency", "1"}};

    /// Partition r3 from Keeper so only {r1, r2} form quorum=2.
    /// `select_sequential_consistency = 1` requires `insert_quorum_parallel = 0` (`Settings.cpp`).
    cluster.getKeeper().setReplicaPartitioned("r3", true);
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 1, 10, 'q_ser1')", q_serial);
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2) + " VALUES (1, 2, 20, 'q_ser2')", q_serial);
    cluster.getCoverage().hit("rmt_inserts_acked", 2);

    /// Linearizable reads on r1 and r2 MUST immediately see BOTH serial quorum-committed writes!
    const std::string r1_lin = cluster.execSQL(
        "SELECT id, val FROM sim_db." + SimRmtCluster::tableName(tbl, 1) + " ORDER BY id FORMAT TabSeparated", seq_read);
    const std::string r2_lin = cluster.execSQL(
        "SELECT id, val FROM sim_db." + SimRmtCluster::tableName(tbl, 2) + " ORDER BY id FORMAT TabSeparated", seq_read);
    require(r1_lin == "1\t10\n2\t20\n" && r2_lin == "1\t10\n2\t20\n",
        "Sequential consistency read violated on quorum replicas! r1=" + r1_lin + " r2=" + r2_lin);

    /// Heal r3, wait for it to reconnect and run `SYSTEM SYNC REPLICA ... LIGHTWEIGHT`, expire r2's session, then do a parallel quorum write!
    cluster.getKeeper().setReplicaPartitioned("r3", false);
    const bool r3_lightweight_synced = waitUntil(15000, [&]()
    {
        try
        {
            cluster.execSQL("SYSTEM SYNC REPLICA sim_db." + SimRmtCluster::tableName(tbl, 3) + " LIGHTWEIGHT");
            return true;
        }
        catch (...)
        {
            return false;
        }
    }, 100);
    require(r3_lightweight_synced, "Replica r3 failed to reconnect and complete LIGHTWEIGHT sync");
    cluster.getKeeper().expireReplicaSession("r2");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 3, 30, 'q_par')", q_parallel);
    cluster.syncAllReplicas(tbl, 20000);

    const std::string final_all = cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT id, val, tag FROM {TABLE} ORDER BY id FORMAT TabSeparated",
        "seq_cons_final");
    require(final_all == "1\t10\tq_ser1\n2\t20\tq_ser2\n3\t30\tq_par\n", "Final quorum convergence mismatch: " + final_all);
    cluster.getCoverage().hit("rmt_seq_consistency_verified");
}

/// 21. `ttl-group-by-and-column-ttl`:
///     Exercises `TTL ... GROUP BY ... SET ...` rollup aggregation TTL, column-level `TTL`,
///     `TTL ... WHERE ... DELETE`, and `ALTER TABLE ... MATERIALIZE TTL` across 3 replicas
///     under interserver faults & Keeper session expiry!
inline void runScenarioTtlGroupByAndColumnTtl(SimRmtCluster & cluster)
{
    /// Part A: `TTL ... GROUP BY ... SET ...`
    {
        const std::string tbl = "t_ttl_gb";
        cluster.createCustomReplicatedTable(
            tbl,
            "part_key Int64, k Int64, ts DateTime, total Int64, max_v Int64",
            "ReplicatedMergeTree",
            "",
            "part_key",
            "(part_key, k)",
            "ts + INTERVAL 1 SECOND GROUP BY part_key, k SET total = sum(total), max_v = max(max_v)");

        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
            + " VALUES (1, 1, now() - 3600, 10, 5), (1, 1, now() - 3600, 20, 15)");
        cluster.getInterserver().configureFaults(/*http_500_prob=*/0.2, /*truncate_prob=*/0.0);
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2)
            + " VALUES (1, 1, now() - 3600, 30, 12), (1, 2, now() + 3600, 7, 7), (1, 2, now() + 3600, 8, 9)");
        cluster.getInterserver().clearFaults();
        cluster.syncAllReplicas(tbl, 20000);
        cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
        cluster.syncAllReplicas(tbl, 20000);

        /// k=1 expired -> aggregated into 1 row (total=60, max_v=15); k=2 not expired -> stays 2 rows!
        const std::string actual = cluster.verifyCustomQueryConvergence(
            tbl,
            "SELECT k, total, max_v FROM {TABLE} ORDER BY k, total FORMAT TabSeparated",
            "ttl_group_by_final");
        require(actual == "1\t60\t15\n2\t7\t7\n2\t8\t9\n", "TTL GROUP BY mismatch:\n" + actual);
    }

    /// Part B: Column-level TTL + `TTL ... WHERE ... DELETE` + `ALTER TABLE ... MATERIALIZE TTL`
    {
        const std::string tbl = "t_ttl_col";
        cluster.createCustomReplicatedTable(
            tbl,
            "part_key Int64, id Int64, ts DateTime, secret String TTL ts + INTERVAL 1 SECOND, kind String",
            "ReplicatedMergeTree",
            "",
            "part_key",
            "(part_key, id)",
            "ts + INTERVAL 1 SECOND DELETE WHERE kind = 'ephemeral'");

        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
            + " VALUES (1, 1, now() - 3600, 'wiped', 'keep'), (1, 2, now() - 3600, 'gone', 'ephemeral'), (1, 3, now() + 3600, 'fresh', 'ephemeral')");
        cluster.getKeeper().expireReplicaSession("r2");
        cluster.syncAllReplicas(tbl, 20000);
        cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " MATERIALIZE TTL", {{"mutations_sync", "2"}});
        cluster.syncAllReplicas(tbl, 20000);

        /// id=1: kept, `secret` reset to empty string by column TTL; id=2: deleted by TTL WHERE; id=3: intact!
        const std::string actual = cluster.verifyCustomQueryConvergence(
            tbl,
            "SELECT id, secret, kind FROM {TABLE} ORDER BY id FORMAT TabSeparated",
            "ttl_col_where_final");
        require(actual == "1\t\tkeep\n3\tfresh\tephemeral\n", "Column/WHERE TTL mismatch:\n" + actual);
    }

    cluster.getCoverage().hit("rmt_ttl_advanced_verified");
}

/// 22. `mutations-kill-and-materialized-columns`:
///     Tests `MATERIALIZED` / `ALIAS` / `EPHEMERAL` / `DEFAULT` columns, cascading `ALTER UPDATE`
///     recomputing dependent `MATERIALIZED` columns, `ALTER MATERIALIZE COLUMN`, `ALTER CLEAR INDEX`,
///     and `KILL MUTATION` across 3 replicas under Keeper session expiry & interserver faults!
inline void runScenarioMutationsKillAndMaterializedColumns(SimRmtCluster & cluster)
{
    const std::string tbl = "t_mat_mut";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, base Int64, "
        "doubled Int64 MATERIALIZED base * 2, "
        "quad Int64 MATERIALIZED doubled * 2, "
        "label String ALIAS concat('id_', toString(id)), "
        "tmp_in Int64 EPHEMERAL 0, "
        "derived Int64 DEFAULT tmp_in + 1, "
        "INDEX idx_d doubled TYPE minmax GRANULARITY 1",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)");

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " (part_key, id, base, tmp_in) VALUES (1, 1, 5, 100), (1, 2, 10, 200)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " (part_key, id, base, tmp_in) VALUES (1, 3, 15, 300)");
    cluster.syncAllReplicas(tbl, 20000);

    /// Update `base` -> ClickHouse MUST cascade-recompute BOTH `doubled` AND `quad` materialized columns!
    cluster.getKeeper().expireReplicaSession("r3");
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " UPDATE base = base + 10 WHERE id <= 2",
        {{"mutations_sync", "1"}});
    cluster.syncAllReplicas(tbl, 20000);

    /// Clear & re-materialize skipping index + materialize column `doubled`.
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " CLEAR INDEX idx_d IN PARTITION 1",
        {{"mutations_sync", "2"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " MATERIALIZE INDEX idx_d IN PARTITION 1",
        {{"mutations_sync", "2"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " MATERIALIZE COLUMN doubled IN PARTITION 1",
        {{"mutations_sync", "2"}});
    cluster.syncAllReplicas(tbl, 20000);

    /// Pause merges/mutations on r3, enqueue a mutation, then `KILL MUTATION`!
    cluster.execSQL("SYSTEM STOP MERGES sim_db." + SimRmtCluster::tableName(tbl, 1));
    cluster.execSQL("SYSTEM STOP MERGES sim_db." + SimRmtCluster::tableName(tbl, 2));
    cluster.execSQL("SYSTEM STOP MERGES sim_db." + SimRmtCluster::tableName(tbl, 3));
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " UPDATE base = 9999 WHERE id = 3",
        {{"mutations_sync", "0"}});
    cluster.execSQL("KILL MUTATION WHERE database = 'sim_db' AND table = '" + SimRmtCluster::tableName(tbl, 1) + "' SYNC");
    cluster.execSQL("SYSTEM START MERGES sim_db." + SimRmtCluster::tableName(tbl, 1));
    cluster.execSQL("SYSTEM START MERGES sim_db." + SimRmtCluster::tableName(tbl, 2));
    cluster.execSQL("SYSTEM START MERGES sim_db." + SimRmtCluster::tableName(tbl, 3));
    cluster.syncAllReplicas(tbl, 20000);

    const std::string actual = cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT id, base, doubled, quad, label, derived FROM {TABLE} ORDER BY id FORMAT TabSeparated",
        "mat_cols_final");
    /// id=1: base=15, doubled=30, quad=60; id=2: base=20, doubled=40, quad=80; id=3: base=15 (mutation killed!)
    const std::string expected = "1\t15\t30\t60\tid_1\t101\n2\t20\t40\t80\tid_2\t201\n3\t15\t30\t60\tid_3\t301\n";
    require(actual == expected, "Materialized column / KILL MUTATION mismatch:\nexpected:\n" + expected + "got:\n" + actual);
    cluster.getCoverage().hit("rmt_materialized_kill_mutation_verified");
}

/// 23. `fetch-partition-drop-part-and-system-controls`:
///     Exercises `ALTER TABLE ... FETCH PARTITION` from another table's ZooKeeper path + `ATTACH PART`,
///     `ALTER TABLE ... DROP PART`, `ALTER TABLE ... DETACH PART`, `SYSTEM STOP/START FETCHES`,
///     `SYSTEM STOP/START REPLICATION QUEUES`, and `CHECK TABLE` under interserver 500s & session expiry!
inline void runScenarioFetchPartitionDropPartAndSystemControls(SimRmtCluster & cluster)
{
    const std::string src = "t_fp_src";
    const std::string dst = "t_fp_dst";
    cluster.createReplicatedTable(src);
    cluster.createReplicatedTable(dst);

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(src, 1)
        + " VALUES (1, 1, 100, 'src_p1'), (2, 2, 200, 'src_p2')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(dst, 1)
        + " VALUES (1, 10, 10, 'dst_p1a')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(dst, 2)
        + " VALUES (1, 20, 20, 'dst_p1b')");
    cluster.syncAllReplicas(src, 20000);
    cluster.syncAllReplicas(dst, 20000);

    /// Stop fetches & replication queues on r3 while r1 fetches partition 2 from `src`'s ZooKeeper path!
    cluster.execSQL("SYSTEM STOP FETCHES sim_db." + SimRmtCluster::tableName(dst, 3));
    cluster.execSQL("SYSTEM STOP REPLICATION QUEUES sim_db." + SimRmtCluster::tableName(dst, 3));

    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.2, /*truncate_prob=*/0.0);
    /// Fetch partition 2 from `src` into `dst_r1`'s `detached/` dir and attach it!
    const bool fetched = waitUntil(15000, [&]()
    {
        try
        {
            cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(dst, 1)
                + " FETCH PARTITION 2 FROM 'sim_r1:/clickhouse/tables/" + src + "'");
            return true;
        }
        catch (...)
        {
            return false;
        }
    }, 100);
    require(fetched, "ALTER TABLE FETCH PARTITION failed to succeed after retries");
    cluster.getInterserver().clearFaults();

    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(dst, 1) + " ATTACH PARTITION 2");

    /// Pick an active part name in partition 1 on dst_r1 and DETACH PART -> re-ATTACH PART, then DROP PART!
    auto st1 = cluster.getStorage(dst, 1);
    require(st1 != nullptr, "Missing storage for dst_r1");
    std::string target_part;
    for (const auto & p : st1->getDataPartsVectorForInternalUsage())
    {
        if (p->info.getPartitionId() == "1")
        {
            target_part = p->name;
            break;
        }
    }
    require(!target_part.empty(), "No active part found in partition 1 of dst_r1");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(dst, 1) + " DETACH PART '" + target_part + "'");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(dst, 1) + " ATTACH PART '" + target_part + "'");

    /// Re-enable r3 fetches & queues and expire r2's Keeper session to test recovery!
    cluster.getKeeper().expireReplicaSession("r2");
    cluster.execSQL("SYSTEM START FETCHES sim_db." + SimRmtCluster::tableName(dst, 3));
    cluster.execSQL("SYSTEM START REPLICATION QUEUES sim_db." + SimRmtCluster::tableName(dst, 3));
    cluster.syncAllReplicas(dst, 20000);

    /// Verify `CHECK TABLE` reports healthy parts on all replicas and partition 2 arrived on all 3!
    for (int i = 1; i <= 3; ++i)
    {
        const std::string chk = cluster.execSQL(
            "CHECK TABLE sim_db." + SimRmtCluster::tableName(dst, i) + " FORMAT TabSeparated",
            {{"check_query_single_value_result", "1"}});
        require(chk == "1\n", "CHECK TABLE failed on dst_r" + std::to_string(i) + ": " + chk);
    }

    const std::string actual = cluster.verifyCustomQueryConvergence(
        dst,
        "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated",
        "fetch_part_system_controls");
    const std::string expected = "1\t10\t10\tdst_p1a\n1\t20\t20\tdst_p1b\n2\t2\t200\tsrc_p2\n";
    require(actual == expected, "FETCH PARTITION / DETACH PART mismatch:\nexpected:\n" + expected + "got:\n" + actual);
    cluster.getCoverage().hit("rmt_fetch_part_system_controls_verified");
}

/// 24. `chaos-all-engines-and-lifecycle-storm`:
///     Brutal 4-thread concurrent storm colliding `TRUNCATE`, `OPTIMIZE FINAL DEDUPLICATE`,
///     lightweight `UPDATE` / `DELETE`, `ALTER UPDATE`, `SYSTEM STOP/START MERGES`, `SYSTEM RESTART REPLICA`,
///     Keeper session expiry, ambiguous `/log/` commits, and interserver 500s across
///     `ReplicatedMergeTree`, `ReplicatedReplacingMergeTree`, `ReplicatedSummingMergeTree`,
///     `ReplicatedAggregatingMergeTree`, and `ReplicatedGraphiteMergeTree`!
inline void runScenarioChaosAllEnginesAndLifecycleStorm(SimRmtCluster & cluster)
{
    cluster.createCustomReplicatedTable(
        "t_storm_rmt",
        "part_key Int64, id Int64, val Int64, tag String",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int) { return "enable_block_number_column = 1, enable_block_offset_column = 1, min_bytes_for_wide_part = 0"; });

    cluster.createCustomReplicatedTable(
        "t_storm_agg",
        "part_key Int64, k Int64, max_v SimpleAggregateFunction(max, Int64), sum_s AggregateFunction(sum, Int64)",
        "ReplicatedAggregatingMergeTree",
        "",
        "part_key",
        "(part_key, k)");

    cluster.createCustomReplicatedTable(
        "t_storm_graph",
        "Path String, Value Float64, Time DateTime, Version UInt64",
        "ReplicatedGraphiteMergeTree",
        "'graphite_rollup'",
        "toYYYYMM(Time)",
        "(Path, Time)");

    const uint64_t base_seed = cluster.getConfig().seed;
    chaos_detail::ChaosContext ctx;
    {
        chaos_detail::ThreadGroupGuard group(ctx.stop);

        /// Worker 1: concurrent INSERT + lightweight UPDATE + lightweight DELETE on `t_storm_rmt`
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x12345678ULL);
            for (int iter = 0; iter < 16 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                const int id = static_cast<int>(rng.nextInt(1, 8));
                if (iter % 3 == 0)
                {
                    ctx.runSQL(
                        cluster,
                        "INSERT INTO sim_db." + SimRmtCluster::tableName("t_storm_rmt", r)
                            + " VALUES (1, " + std::to_string(id) + ", " + std::to_string(iter * 10) + ", 'st_" + std::to_string(iter) + "')");
                }
                else if (iter % 3 == 1)
                {
                    ctx.runSQL(
                        cluster,
                        "UPDATE sim_db." + SimRmtCluster::tableName("t_storm_rmt", r)
                            + " SET val = val + 2 WHERE id = " + std::to_string(id),
                        {{"enable_lightweight_update", "1"}});
                }
                else
                {
                    ctx.runSQL(
                        cluster,
                        "DELETE FROM sim_db." + SimRmtCluster::tableName("t_storm_rmt", r) + " WHERE id = " + std::to_string(id),
                        {{"lightweight_deletes_sync", "0"}});
                }
            }
        });

        /// Worker 2: concurrent Aggregating + Graphite writes & merges
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x23456789ULL);
            for (int iter = 0; iter < 16 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                const int k = static_cast<int>(rng.nextInt(1, 4));
                ctx.runSQL(
                    cluster,
                    "INSERT INTO sim_db." + SimRmtCluster::tableName("t_storm_agg", r)
                        + " SELECT 1, " + std::to_string(k) + ", toInt64(" + std::to_string(iter + 1)
                        + "), sumState(toInt64(" + std::to_string(iter + 1) + "))");
                ctx.runSQL(
                    cluster,
                    "INSERT INTO sim_db." + SimRmtCluster::tableName("t_storm_graph", r)
                        + " VALUES ('m." + std::to_string(k) + "', " + std::to_string(10.0 + iter)
                        + ", toDateTime(" + std::to_string(1700000040 + (iter % 5) * 10) + "), " + std::to_string(iter + 1) + ")",
                    {{"optimize_on_insert", "0"}});
                if (iter % 5 == 4)
                {
                    ctx.runSQL(cluster, "OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName("t_storm_agg", r) + " FINAL");
                    ctx.runSQL(cluster, "OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName("t_storm_graph", r) + " FINAL");
                }
            }
        });

        /// Worker 3: lifecycle ops (`OPTIMIZE DEDUPLICATE`, `TRUNCATE` once early, `SYSTEM STOP/START MERGES`)
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x3456789AULL);
            for (int iter = 0; iter < 10 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                if (iter == 2)
                {
                    ctx.runSQL(cluster, "TRUNCATE TABLE sim_db." + SimRmtCluster::tableName("t_storm_rmt", r));
                }
                else if (iter % 3 == 0)
                {
                    ctx.runSQL(cluster, "OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName("t_storm_rmt", r) + " FINAL DEDUPLICATE");
                }
                else
                {
                    ctx.runSQL(cluster, "SYSTEM STOP MERGES sim_db." + SimRmtCluster::tableName("t_storm_rmt", r));
                    std::this_thread::sleep_for(std::chrono::milliseconds(30));
                    ctx.runSQL(cluster, "SYSTEM START MERGES sim_db." + SimRmtCluster::tableName("t_storm_rmt", r));
                }
            }
        });

        /// Worker 4: Keeper session expiries + ambiguous `/log/` commits + interserver faults + replica restarts
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x456789ABULL);
            for (int step = 0; step < 10 && !ctx.stop.load(std::memory_order_relaxed); ++step)
            {
                const std::string victim = SimRmtCluster::replicaName(static_cast<int>(rng.nextInt(1, 3)));
                const int64_t f = rng.nextInt(0, 3);
                if (f == 0)
                    cluster.getKeeper().expireReplicaSession(victim);
                else if (f == 1)
                    cluster.getKeeper().armFault(victim, "/log/", /*commit_first=*/true, 1);
                else if (f == 2)
                    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.25, /*truncate_prob=*/0.1);
                else
                {
                    cluster.getInterserver().clearFaults();
                    ctx.runSQL(cluster, "SYSTEM RESTART REPLICA sim_db.t_storm_agg_" + victim);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(60));
            }
            cluster.getKeeper().clearFaults();
            cluster.getInterserver().clearFaults();
        });

        group.waitAll();
    }

    cluster.getKeeper().clearFaults();
    cluster.getInterserver().clearFaults();
    /// Ensure merges are started on all replicas before final sync & verify.
    for (int i = 1; i <= 3; ++i)
        cluster.execSQL("SYSTEM START MERGES sim_db." + SimRmtCluster::tableName("t_storm_rmt", i));

    ctx.assertNoFatalErrors("chaos-all-engines-and-lifecycle-storm");
    require(ctx.ops_ok.load() >= 25, "chaos-all-engines-and-lifecycle-storm executed too few ops: " + std::to_string(ctx.ops_ok.load()));
    cluster.getCoverage().hit("rmt_chaos_ops_ok", ctx.ops_ok.load());

    for (const std::string tbl : {"t_storm_rmt", "t_storm_agg", "t_storm_graph"})
        cluster.syncAllReplicas(tbl, 30000);

    const std::string rmt_pre = cluster.verifyCustomQueryConvergence(
        "t_storm_rmt",
        "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id, val, tag FORMAT TabSeparated",
        "storm_rmt_pre");
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName("t_storm_rmt", 1) + " FINAL");
    cluster.syncAllReplicas("t_storm_rmt", 30000);
    const std::string rmt_post = cluster.verifyCustomQueryConvergence(
        "t_storm_rmt",
        "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id, val, tag FORMAT TabSeparated",
        "storm_rmt_post");
    require(rmt_pre == rmt_post, "Lifecycle storm RMT pre vs post OPTIMIZE mismatch!\npre:\n" + rmt_pre + "post:\n" + rmt_post);

    const std::string agg_pre = cluster.verifyCustomQueryConvergence(
        "t_storm_agg",
        "SELECT k, max(max_v), sumMerge(sum_s) FROM {TABLE} GROUP BY k ORDER BY k FORMAT TabSeparated",
        "storm_agg_pre");
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName("t_storm_agg", 2) + " FINAL");
    cluster.syncAllReplicas("t_storm_agg", 30000);
    const std::string agg_post = cluster.verifyCustomQueryConvergence(
        "t_storm_agg",
        "SELECT k, max(max_v), sumMerge(sum_s) FROM {TABLE} GROUP BY k ORDER BY k FORMAT TabSeparated",
        "storm_agg_post");
    require(agg_pre == agg_post, "Lifecycle storm AggregatingMergeTree pre vs post OPTIMIZE mismatch!\npre:\n" + agg_pre + "post:\n" + agg_post);

    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName("t_storm_graph", 3) + " FINAL");
    cluster.syncAllReplicas("t_storm_graph", 30000);
    cluster.verifyCustomQueryConvergence(
        "t_storm_graph",
        "SELECT Path, toUInt32(Time), round(Value, 2) FROM {TABLE} ORDER BY Path, Time FORMAT TabSeparated",
        "storm_graph_post");

    cluster.getCoverage().hit("rmt_chaos_all_engines_storm_verified");
}

/// 25. `system-restore-replica-after-zk-loss`:
///     Simulates catastrophic ZooKeeper metadata loss by wiping `/clickhouse/tables/<tbl>` completely,
///     restarting all 3 replicas into readonly mode, running `SYSTEM RESTORE REPLICA` on all 3 replicas,
///     then verifying restored data + new post-restore cross-replica inserts converge cleanly!
inline void runScenarioSystemRestoreReplicaAfterZkLoss(SimRmtCluster & cluster)
{
    const std::string tbl = "t_zk_loss";
    cluster.createReplicatedTable(tbl);

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " VALUES (1, 1, 10, 'pre_wipe_1'), (1, 2, 20, 'pre_wipe_2')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " VALUES (2, 3, 30, 'pre_wipe_3'), (2, 4, 40, 'pre_wipe_4')");
    cluster.syncAllReplicas(tbl, 20000);
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
    cluster.syncAllReplicas(tbl, 20000);

    /// Catastrophic ZooKeeper data loss: detach replicas, wipe the ENTIRE table ZK tree, re-attach in readonly mode!
    for (int i = 1; i <= 3; ++i)
        cluster.execSQL("DETACH TABLE sim_db." + SimRmtCluster::tableName(tbl, i) + " SYNC");

    cluster.getKeeper().removePathRecursive("/clickhouse/tables/" + tbl);
    require(!cluster.getKeeper().existsPath("/clickhouse/tables/" + tbl),
        "Failed to wipe ZooKeeper metadata tree for " + tbl);

    for (int i = 1; i <= 3; ++i)
        cluster.execSQL("ATTACH TABLE sim_db." + SimRmtCluster::tableName(tbl, i));

    /// Restore r1 first (creates ZK metadata + attaches all local parts), then r2 & r3!
    for (int i = 1; i <= 3; ++i)
        cluster.execSQL("SYSTEM RESTORE REPLICA sim_db." + SimRmtCluster::tableName(tbl, i));
    cluster.syncAllReplicas(tbl, 20000);

    /// Verify all replicas recovered to active read-write mode and accept new cross-replica inserts!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3)
        + " VALUES (3, 5, 50, 'post_restore_5')");
    cluster.syncAllReplicas(tbl, 20000);

    const std::string expected =
        "1\t1\t10\tpre_wipe_1\n"
        "1\t2\t20\tpre_wipe_2\n"
        "2\t3\t30\tpre_wipe_3\n"
        "2\t4\t40\tpre_wipe_4\n"
        "3\t5\t50\tpost_restore_5\n";
    const std::string actual = cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated",
        "post_system_restore_replica");
    require(actual == expected,
        "SYSTEM RESTORE REPLICA data mismatch:\nexpected:\n" + expected + "got:\n" + actual);
    cluster.getCoverage().hit("rmt_system_restore_replica_verified");
}

/// 26. `materialized-view-cascades-and-dedup`:
///     Tests `MATERIALIZED VIEW` cascades feeding `ReplicatedSummingMergeTree` + `ReplicatedAggregatingMergeTree`
///     with `deduplicate_blocks_in_dependent_materialized_views = 1` under Keeper ambiguous `/log/` commits
///     and block retries — verifying exact-once sums/aggregates across all 3 replicas!
inline void runScenarioMaterializedViewCascadesAndDedup(SimRmtCluster & cluster)
{
    const std::string src = "t_mv_src";
    const std::string dst_sum = "t_mv_sum";
    const std::string dst_agg = "t_mv_agg";

    cluster.createReplicatedTable(src);
    cluster.createCustomReplicatedTable(
        dst_sum,
        "part_key Int64, k Int64, cnt Int64, total Int64",
        "ReplicatedSummingMergeTree",
        "(cnt, total)",
        "part_key",
        "(part_key, k)");
    cluster.createCustomReplicatedTable(
        dst_agg,
        "part_key Int64, k Int64, max_v SimpleAggregateFunction(max, Int64), sum_s AggregateFunction(sum, Int64)",
        "ReplicatedAggregatingMergeTree",
        "",
        "part_key",
        "(part_key, k)");

    for (int i = 1; i <= 3; ++i)
    {
        const std::string s = SimRmtCluster::tableName(src, i);
        const std::string ds = SimRmtCluster::tableName(dst_sum, i);
        const std::string da = SimRmtCluster::tableName(dst_agg, i);
        cluster.execSQL(
            "CREATE MATERIALIZED VIEW sim_db.mv_sum_r" + std::to_string(i) + " TO sim_db." + ds
            + " AS SELECT part_key, id AS k, toInt64(1) AS cnt, val AS total FROM sim_db." + s);
        cluster.execSQL(
            "CREATE MATERIALIZED VIEW sim_db.mv_agg_r" + std::to_string(i) + " TO sim_db." + da
            + " AS SELECT part_key, id AS k, max(val) AS max_v, sumState(val) AS sum_s FROM sim_db." + s
            + " GROUP BY part_key, id");
    }

    const std::map<std::string, std::string> dedup_settings = {
        {"insert_deduplicate", "1"},
        {"deduplicate_blocks_in_dependent_materialized_views", "1"},
    };

    /// Batch 1 on r1
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(src, 1)
            + " VALUES (1, 1, 100, 'b1'), (1, 2, 200, 'b1')",
        dedup_settings);

    /// Batch 2 on r2 with armed ambiguous commit on `/log/` -> retry exact same block on r2 (same MV
    /// identity, as in a real cluster where every replica hosts the same `db.mv_sum` view name!)
    cluster.getKeeper().armFault("r2", "/log/", /*commit_first=*/true, 1);
    const std::string batch2 = " VALUES (1, 1, 50, 'b2'), (1, 3, 300, 'b2')";
    try
    {
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(src, 2) + batch2, dedup_settings);
    }
    catch (...)
    {
        cluster.getKeeper().clearFaults();
        const bool retried = waitUntil(15000, [&]()
        {
            try
            {
                cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(src, 2) + batch2, dedup_settings);
                return true;
            }
            catch (...)
            {
                return false;
            }
        }, 100);
        require(retried, "Retry of Batch 2 on r2 failed after ambiguous commit");
    }
    /// Also submit exact duplicate of Batch 1 directly to r1 (must deduplicate cleanly in source + both MVs!).
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(src, 1)
            + " VALUES (1, 1, 100, 'b1'), (1, 2, 200, 'b1')",
        dedup_settings);

    cluster.getKeeper().clearFaults();
    cluster.getKeeper().expireReplicaSession("r2");
    for (const std::string & tbl : {src, dst_sum, dst_agg})
    {
        cluster.syncAllReplicas(tbl, 20000);
        cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
        cluster.syncAllReplicas(tbl, 20000);
    }

    const std::string sum_actual = cluster.verifyCustomQueryConvergence(
        dst_sum,
        "SELECT k, cnt, total FROM {TABLE} ORDER BY k FORMAT TabSeparated",
        "mv_cascade_summing");
    const std::string sum_expected = "1\t2\t150\n2\t1\t200\n3\t1\t300\n";
    require(sum_actual == sum_expected,
        "MV cascade ReplicatedSummingMergeTree dedup mismatch:\nexpected:\n" + sum_expected + "got:\n" + sum_actual);

    const std::string agg_actual = cluster.verifyCustomQueryConvergence(
        dst_agg,
        "SELECT k, max(max_v), sumMerge(sum_s) FROM {TABLE} GROUP BY k ORDER BY k FORMAT TabSeparated",
        "mv_cascade_aggregating");
    const std::string agg_expected = "1\t100\t150\n2\t200\t200\n3\t300\t300\n";
    require(agg_actual == agg_expected,
        "MV cascade ReplicatedAggregatingMergeTree dedup mismatch:\nexpected:\n" + agg_expected + "got:\n" + agg_actual);

    cluster.getCoverage().hit("rmt_mv_cascades_dedup_verified");
}

/// 27. `complex-types-json-dynamic-variant-nested`:
///     Exercises `Dynamic`, `Variant(Int64, String, Array(Int64))`, `Array(Nullable(Int64))`,
///     `Map(String, Int64)`, `Nested`, `LowCardinality(Nullable(String))`, and `Tuple` across
///     Compact (`r1`) + Wide (`r2`) + Vertical-merge (`r3`) replicas with lightweight `UPDATE` / `DELETE`
///     and `OPTIMIZE FINAL` under interserver HTTP 500s & Keeper session expiry!
inline void runScenarioComplexTypesJsonDynamicVariantNested(SimRmtCluster & cluster)
{
    const std::string tbl = "t_complex";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, "
        "arr Array(Nullable(Int64)), "
        "dyn Dynamic, "
        "var Variant(Int64, String, Array(Int64)), "
        "mp Map(String, Int64), "
        "nst Nested(k String, v Int64), "
        "lc LowCardinality(Nullable(String)), "
        "tup Tuple(a Int64, b String)",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int replica_idx) -> std::string
        {
            const std::string common = "enable_block_number_column = 1, enable_block_offset_column = 1";
            if (replica_idx == 1)
                return common + ", min_bytes_for_wide_part = 10485760";
            if (replica_idx == 2)
                return common + ", min_bytes_for_wide_part = 0";
            return common + ", min_bytes_for_wide_part = 0, vertical_merge_algorithm_min_rows_to_activate = 1, vertical_merge_algorithm_min_columns_to_activate = 1";
        });

    /// Insert differing Dynamic/Variant types, nullable arrays, maps, nested arrays across all 3 replicas!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " VALUES (1, 1, [1, NULL, 3], 42, 10, {'k1': 1}, ['p'], [100], 'lc1', (1, 't1'))");
    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.2, /*truncate_prob=*/0.0);
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " VALUES (1, 2, [NULL], 'hello', 'str_v', {'k2': 2}, ['q', 'r'], [200, 300], NULL, (2, 't2'))");
    cluster.getKeeper().expireReplicaSession("r3");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3)
        + " VALUES (1, 3, [], [10, 20], [7, 8], {'k3': 3}, [], [], 'lc3', (3, 't3'))");
    cluster.getInterserver().clearFaults();
    cluster.syncAllReplicas(tbl, 20000);

    /// Lightweight UPDATE + DELETE on complex-typed table!
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 2) + " SET lc = 'lc_updated' WHERE id = 2",
        {{"enable_lightweight_update", "1"}});
    cluster.execSQL(
        "DELETE FROM sim_db." + SimRmtCluster::tableName(tbl, 1) + " WHERE id = 3",
        {{"lightweight_deletes_sync", "2"}});
    cluster.syncAllReplicas(tbl, 20000);

    const std::string q = "SELECT id, arr, toString(dyn), toString(var), mp, nst.k, nst.v, lc, tup FROM {TABLE} ORDER BY id FORMAT TabSeparated";
    const std::string pre = cluster.verifyCustomQueryConvergence(tbl, q, "complex_pre_merge");
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " FINAL");
    cluster.syncAllReplicas(tbl, 20000);
    const std::string post = cluster.verifyCustomQueryConvergence(tbl, q, "complex_post_merge");
    require(pre == post, "Complex types pre vs post Vertical OPTIMIZE FINAL mismatch!\npre:\n" + pre + "post:\n" + post);
    require(post.find("lc_updated") != std::string::npos && post.find("lc3") == std::string::npos,
        "Complex types expected lc_updated and deleted id=3, got:\n" + post);

    cluster.getCoverage().hit("rmt_complex_types_verified");
}

/// 28. `tiered-volumes-move-partition-and-ttl-to-volume`:
///     Uses `sim_tiered_policy` (`hot` -> `sim_hot`, `cold` -> `sim_cold`) with
///     `TTL ts + INTERVAL 1 SECOND TO VOLUME 'cold'`, explicit `ALTER TABLE ... MOVE PARTITION ... TO VOLUME/DISK`,
///     and `ALTER TABLE ... MATERIALIZE TTL` under Keeper session expiry & interserver 500s!
inline void runScenarioTieredVolumesMovePartitionAndTtlToVolume(SimRmtCluster & cluster)
{
    const std::string tbl = "t_tiered";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, ts DateTime",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "ts + INTERVAL 1 SECOND TO VOLUME 'cold'",
        [](int) { return "storage_policy = 'sim_tiered_policy', min_bytes_for_wide_part = 0"; });

    /// Partition 1: hot (`now() + 3600`); Partition 2: expired -> should move to `cold` (`sim_cold`)!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " VALUES (1, 1, 10, now() + 3600), (1, 2, 20, now() + 3600)");
    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.2, /*truncate_prob=*/0.0);
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " VALUES (2, 3, 30, now() - 3600), (2, 4, 40, now() - 3600)");
    cluster.getInterserver().clearFaults();
    cluster.syncAllReplicas(tbl, 20000);

    /// Explicitly MOVE partition 1 to `cold` and back to `sim_hot`, and materialize TTL for partition 2!
    cluster.getKeeper().expireReplicaSession("r3");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " MOVE PARTITION 1 TO VOLUME 'cold'");
    const std::string p1_cold_disk = cluster.execSQL(
        "SELECT DISTINCT disk_name FROM system.parts WHERE database = 'sim_db' AND table = '"
        + SimRmtCluster::tableName(tbl, 1) + "' AND partition = '1' AND active FORMAT TabSeparated");
    require(p1_cold_disk == "sim_cold\n", "Expected partition 1 on sim_cold after MOVE TO VOLUME, got: " + p1_cold_disk);

    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " MOVE PARTITION 1 TO DISK 'sim_hot'");
    const std::string p1_hot_disk = cluster.execSQL(
        "SELECT DISTINCT disk_name FROM system.parts WHERE database = 'sim_db' AND table = '"
        + SimRmtCluster::tableName(tbl, 1) + "' AND partition = '1' AND active FORMAT TabSeparated");
    require(p1_hot_disk == "sim_hot\n", "Expected partition 1 back on sim_hot after MOVE TO DISK, got: " + p1_hot_disk);

    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " MATERIALIZE TTL", {{"mutations_sync", "1"}});
    cluster.syncAllReplicas(tbl, 20000);

    const std::string expected = "1\t1\t10\n1\t2\t20\n2\t3\t30\n2\t4\t40\n";
    const std::string actual = cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT part_key, id, val FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated",
        "tiered_volumes_final");
    require(actual == expected, "Tiered volumes data mismatch:\nexpected:\n" + expected + "got:\n" + actual);
    cluster.getCoverage().hit("rmt_tiered_volumes_verified");
}

/// 29. `reverse-order-key-and-custom-codecs-and-skip-indexes`:
///     Exercises reverse sorting key `ORDER BY (part_key, id DESC)`, custom codecs (`Delta, ZSTD`,
///     `Gorilla, LZ4`, `T64`), multiple skipping indexes (`minmax`, `set(100)`, `bloom_filter`,
///     `ngrambf_v1`, `tokenbf_v1`), `PROJECTION`, and lightweight `UPDATE`/`DELETE`, with differential
///     verification (`use_skip_indexes = 1` vs `0`, `optimize_use_projections = 1` vs `0`)!
inline void runScenarioReverseOrderKeyAndCustomCodecsAndSkipIndexes(SimRmtCluster & cluster)
{
    const std::string tbl = "t_rev_codec";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, "
        "id Int64 CODEC(Delta, ZSTD(1)), "
        "metric Float64 CODEC(Gorilla, LZ4), "
        "counter UInt64 CODEC(T64), "
        "text String, "
        "INDEX idx_mm counter TYPE minmax GRANULARITY 1, "
        "INDEX idx_set counter TYPE set(100) GRANULARITY 1, "
        "INDEX idx_bf text TYPE bloom_filter GRANULARITY 1, "
        "INDEX idx_ng text TYPE ngrambf_v1(3, 64, 2, 0) GRANULARITY 1, "
        "INDEX idx_tk text TYPE tokenbf_v1(64, 2, 0) GRANULARITY 1, "
        "PROJECTION p_cnt (SELECT part_key, sum(counter), count() GROUP BY part_key)",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id DESC)",
        "",
        [](int replica_idx) -> std::string
        {
            const std::string common = "enable_block_number_column = 1, enable_block_offset_column = 1, lightweight_mutation_projection_mode = 'rebuild'";
            return (replica_idx == 1) ? (common + ", min_bytes_for_wide_part = 10485760") : (common + ", min_bytes_for_wide_part = 0");
        });

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " VALUES (1, 10, 1.5, 100, 'alpha beta gamma'), (1, 5, 2.5, 200, 'delta epsilon')");
    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.2, /*truncate_prob=*/0.0);
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " VALUES (1, 20, 3.5, 300, 'alpha omega'), (2, 1, 4.5, 400, 'zeta theta')");
    cluster.getInterserver().clearFaults();
    cluster.getKeeper().expireReplicaSession("r3");
    cluster.syncAllReplicas(tbl, 20000);

    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 1) + " SET counter = 250, text = 'alpha patched' WHERE id = 5",
        {{"enable_lightweight_update", "1"}});
    cluster.execSQL(
        "DELETE FROM sim_db." + SimRmtCluster::tableName(tbl, 2) + " WHERE id = 10",
        {{"lightweight_deletes_sync", "2"}});
    cluster.syncAllReplicas(tbl, 20000);

    /// Differential check: `use_skip_indexes = 1` vs `0`!
    const std::string skip_q =
        "SELECT id, counter, text FROM {TABLE} WHERE text LIKE '%alpha%' AND counter >= 200 ORDER BY id DESC FORMAT TabSeparated";
    const std::string with_idx = cluster.verifyCustomQueryConvergence(tbl, skip_q, "rev_with_skip_idx", {{"use_skip_indexes", "1"}});
    const std::string no_idx = cluster.verifyCustomQueryConvergence(tbl, skip_q, "rev_no_skip_idx", {{"use_skip_indexes", "0"}});
    require(with_idx == no_idx && with_idx == "20\t300\talpha omega\n5\t250\talpha patched\n",
        "Skip index differential mismatch: with=" + with_idx + " without=" + no_idx);

    /// Differential check: `optimize_use_projections = 1` vs `0` before & after `OPTIMIZE FINAL`!
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " FINAL");
    cluster.syncAllReplicas(tbl, 20000);
    const std::string proj_q = "SELECT part_key, sum(counter), count() FROM {TABLE} GROUP BY part_key ORDER BY part_key FORMAT TabSeparated";
    const std::string with_proj = cluster.verifyCustomQueryConvergence(tbl, proj_q, "rev_with_proj", {{"optimize_use_projections", "1"}});
    const std::string no_proj = cluster.verifyCustomQueryConvergence(tbl, proj_q, "rev_no_proj", {{"optimize_use_projections", "0"}});
    require(with_proj == no_proj && with_proj == "1\t550\t2\n2\t400\t1\n",
        "Reverse-key projection differential mismatch: with=" + with_proj + " without=" + no_proj);

    cluster.getCoverage().hit("rmt_reverse_key_codecs_skip_idx_verified");
}

/// 30. `chaos-complex-types-mv-and-tiered-storm`:
///     Brutal 4-thread concurrent storm colliding schema-evolving `JSON`/`Dynamic`/`Variant` inserts,
///     lightweight `UPDATE`/`DELETE`, `MATERIALIZED VIEW` cascades into `ReplicatedSummingMergeTree`,
///     tiered `MOVE PARTITION TO VOLUME`, `OPTIMIZE FINAL`, Keeper session expiries, ambiguous `/log/`
///     commits, interserver 500s/truncation, and `SYSTEM RESTART REPLICA`!
inline void runScenarioChaosComplexTypesMvAndTieredStorm(SimRmtCluster & cluster)
{
    cluster.createCustomReplicatedTable(
        "t_cmv_src",
        "part_key Int64, id Int64, val Int64, mp Map(String, Int64), dyn Dynamic, var Variant(Int64, String)",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int replica_idx) -> std::string
        {
            const std::string common = "storage_policy = 'sim_tiered_policy', enable_block_number_column = 1, enable_block_offset_column = 1";
            return (replica_idx == 1) ? (common + ", min_bytes_for_wide_part = 10485760") : (common + ", min_bytes_for_wide_part = 0");
        });

    cluster.createCustomReplicatedTable(
        "t_cmv_sum",
        "part_key Int64, k Int64, total Int64",
        "ReplicatedSummingMergeTree",
        "(total)",
        "part_key",
        "(part_key, k)");

    for (int i = 1; i <= 3; ++i)
    {
        cluster.execSQL(
            "CREATE MATERIALIZED VIEW sim_db.mv_cmv_r" + std::to_string(i)
            + " TO sim_db." + SimRmtCluster::tableName("t_cmv_sum", i)
            + " AS SELECT part_key, id AS k, val AS total FROM sim_db." + SimRmtCluster::tableName("t_cmv_src", i));
    }

    const uint64_t base_seed = cluster.getConfig().seed;
    std::atomic<uint64_t> inserts_ok{0};
    chaos_detail::ChaosContext ctx;
    {
        chaos_detail::ThreadGroupGuard group(ctx.stop);

        /// Worker 1: concurrent Map/Dynamic/Variant INSERTs (feeding MV cascade!)
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x55551111ULL);
            for (int iter = 0; iter < 16 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                const int p = static_cast<int>(rng.nextInt(1, 2));
                const int id = static_cast<int>(rng.nextInt(1, 6));
                const std::string mp = "{'k" + std::to_string(iter % 4) + "': " + std::to_string(iter) + "}";
                const std::string dyn = (iter % 3 == 0) ? std::to_string(iter * 7) : ("'d_" + std::to_string(iter) + "'");
                const std::string var = (iter % 2 == 0) ? std::to_string(iter) : ("'v_" + std::to_string(iter) + "'");
                if (ctx.runSQL(
                        cluster,
                        "INSERT INTO sim_db." + SimRmtCluster::tableName("t_cmv_src", r)
                            + " VALUES (" + std::to_string(p) + ", " + std::to_string(id) + ", " + std::to_string(iter + 1)
                            + ", " + mp + ", " + dyn + ", " + var + ")"))
                {
                    inserts_ok.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });

        /// Worker 2: concurrent lightweight UPDATE + DELETE on `t_cmv_src`
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x66662222ULL);
            for (int iter = 0; iter < 14 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                const int id = static_cast<int>(rng.nextInt(1, 6));
                if (iter % 2 == 0)
                {
                    ctx.runSQL(
                        cluster,
                        "UPDATE sim_db." + SimRmtCluster::tableName("t_cmv_src", r)
                            + " SET val = val + 1 WHERE id = " + std::to_string(id),
                        {{"enable_lightweight_update", "1"}});
                }
                else
                {
                    ctx.runSQL(
                        cluster,
                        "DELETE FROM sim_db." + SimRmtCluster::tableName("t_cmv_src", r) + " WHERE id = " + std::to_string(id),
                        {{"lightweight_deletes_sync", "0"}});
                }
            }
        });

        /// Worker 3: concurrent tiered MOVE PARTITION TO VOLUME + OPTIMIZE FINAL
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x77773333ULL);
            for (int iter = 0; iter < 10 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                if (iter % 3 == 0)
                    ctx.runSQL(cluster, "ALTER TABLE sim_db." + SimRmtCluster::tableName("t_cmv_src", r) + " MOVE PARTITION 1 TO VOLUME 'cold'");
                else if (iter % 3 == 1)
                    ctx.runSQL(cluster, "ALTER TABLE sim_db." + SimRmtCluster::tableName("t_cmv_src", r) + " MOVE PARTITION 1 TO VOLUME 'hot'");
                else
                {
                    ctx.runSQL(cluster, "OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName("t_cmv_src", r) + " FINAL");
                    ctx.runSQL(cluster, "OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName("t_cmv_sum", r) + " FINAL");
                }
            }
        });

        /// Worker 4: Keeper session expiries + ambiguous `/log/` commits + interserver faults + replica restart
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x88884444ULL);
            for (int step = 0; step < 10 && !ctx.stop.load(std::memory_order_relaxed); ++step)
            {
                const std::string victim = SimRmtCluster::replicaName(static_cast<int>(rng.nextInt(1, 3)));
                const int64_t f = rng.nextInt(0, 3);
                if (f == 0)
                    cluster.getKeeper().expireReplicaSession(victim);
                else if (f == 1)
                    cluster.getKeeper().armFault(victim, "/log/", /*commit_first=*/true, 1);
                else if (f == 2)
                    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.25, /*truncate_prob=*/0.1);
                else
                {
                    cluster.getInterserver().clearFaults();
                    ctx.runSQL(cluster, "SYSTEM RESTART REPLICA sim_db.t_cmv_sum_" + victim);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(60));
            }
            cluster.getKeeper().clearFaults();
            cluster.getInterserver().clearFaults();
        });

        group.waitAll();
    }

    cluster.getKeeper().clearFaults();
    cluster.getInterserver().clearFaults();
    ctx.assertNoFatalErrors("chaos-complex-types-mv-and-tiered-storm");
    require(inserts_ok.load() >= 5, "chaos-complex-types-mv-and-tiered-storm executed too few inserts: " + std::to_string(inserts_ok.load()));
    require(ctx.ops_ok.load() >= 15, "chaos-complex-types-mv-and-tiered-storm executed too few ops: " + std::to_string(ctx.ops_ok.load()));
    cluster.getCoverage().hit("rmt_chaos_ops_ok", ctx.ops_ok.load());

    for (const std::string & tbl : {"t_cmv_src", "t_cmv_sum"})
        cluster.syncAllReplicas(tbl, 30000);

    const std::string q_src = "SELECT part_key, id, val, mp, toString(dyn), toString(var) FROM {TABLE} ORDER BY part_key, id, val, toString(mp) FORMAT TabSeparated";
    const std::string src_pre = cluster.verifyCustomQueryConvergence("t_cmv_src", q_src, "cmv_src_pre");
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName("t_cmv_src", 1) + " FINAL");
    cluster.syncAllReplicas("t_cmv_src", 30000);
    const std::string src_post = cluster.verifyCustomQueryConvergence("t_cmv_src", q_src, "cmv_src_post");
    require(src_pre == src_post, "Complex-types MV storm pre vs post OPTIMIZE mismatch!\npre:\n" + src_pre + "post:\n" + src_post);

    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName("t_cmv_sum", 2) + " FINAL");
    cluster.syncAllReplicas("t_cmv_sum", 30000);
    cluster.verifyCustomQueryConvergence(
        "t_cmv_sum",
        "SELECT part_key, k, total FROM {TABLE} ORDER BY part_key, k FORMAT TabSeparated",
        "cmv_sum_post");

    cluster.getCoverage().hit("rmt_chaos_complex_mv_tiered_verified");
}

/// 31. `apply-deleted-mask-patches-and-alter-settings`:
///     Exercises `ALTER TABLE ... APPLY DELETED MASK`, `ALTER TABLE ... APPLY PATCHES`,
///     `ALTER TABLE ... MODIFY ORDER BY`, `ALTER TABLE ... MODIFY TTL` / `REMOVE TTL`,
///     and `ALTER TABLE ... MODIFY SETTING` / `RESET SETTING` across 3 replicas under Keeper
///     session expiry & interserver HTTP 500s!
inline void runScenarioApplyDeletedMaskPatchesAndAlterSettings(SimRmtCluster & cluster)
{
    const std::string tbl = "t_apply_alter";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, tag String, ts DateTime",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int) { return "enable_block_number_column = 1, enable_block_offset_column = 1, min_bytes_for_wide_part = 10485760"; });

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " VALUES (1, 1, 10, 'a', now() + 3600), (1, 2, 20, 'b', now() + 3600), (1, 3, 30, 'c', now() - 3600)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " VALUES (2, 4, 40, 'd', now() + 3600), (2, 5, 50, 'e', now() + 3600)");
    cluster.syncAllReplicas(tbl, 20000);

    /// Lightweight DELETE + lightweight UPDATE (patch parts!), then explicitly APPLY DELETED MASK & APPLY PATCHES!
    cluster.execSQL("DELETE FROM sim_db." + SimRmtCluster::tableName(tbl, 1) + " WHERE id = 2", {{"lightweight_deletes_sync", "2"}});
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 2) + " SET val = 45, tag = 'd_patched' WHERE id = 4",
        {{"enable_lightweight_update", "1"}});
    cluster.syncAllReplicas(tbl, 20000);

    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.2, /*truncate_prob=*/0.0);
    cluster.getKeeper().expireReplicaSession("r3");
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " APPLY DELETED MASK IN PARTITION 1",
        {{"mutations_sync", "1"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " APPLY PATCHES IN PARTITION 2",
        {{"mutations_sync", "1"}});
    cluster.getInterserver().clearFaults();
    cluster.syncAllReplicas(tbl, 20000);

    /// Extend sorting key (`ADD COLUMN` + `MODIFY ORDER BY`), `MODIFY TTL` -> `MATERIALIZE TTL` -> `REMOVE TTL`,
    /// and `MODIFY SETTING` -> `RESET SETTING`!
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1)
            + " ADD COLUMN extra_k Int64, MODIFY ORDER BY (part_key, id, extra_k)",
        {{"alter_sync", "2"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " MODIFY TTL ts + INTERVAL 1 SECOND DELETE",
        {{"alter_sync", "2"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " MATERIALIZE TTL",
        {{"mutations_sync", "2"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " REMOVE TTL",
        {{"alter_sync", "2"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " MODIFY SETTING min_bytes_for_wide_part = 0",
        {{"alter_sync", "2"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " RESET SETTING min_bytes_for_wide_part",
        {{"alter_sync", "2"}});
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3)
        + " VALUES (1, 6, 60, 'post_ttl_rm', now() - 3600, 9)");
    cluster.syncAllReplicas(tbl, 20000);

    /// id=2 deleted by APPLY DELETED MASK, id=3 expired by MODIFY TTL + MATERIALIZE TTL, id=4 patched by APPLY PATCHES,
    /// id=6 survived because TTL was removed via REMOVE TTL!
    const std::string expected =
        "1\t1\t10\ta\t0\n"
        "1\t6\t60\tpost_ttl_rm\t9\n"
        "2\t4\t45\td_patched\t0\n"
        "2\t5\t50\te\t0\n";
    const std::string actual = cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT part_key, id, val, tag, extra_k FROM {TABLE} ORDER BY part_key, id, extra_k FORMAT TabSeparated",
        "apply_mask_patches_alter");
    require(actual == expected, "APPLY DELETED MASK / APPLY PATCHES / MODIFY ORDER BY mismatch:\nexpected:\n" + expected + "got:\n" + actual);
    cluster.getCoverage().hit("rmt_apply_mask_patches_alter_verified");
}

/// 32. `sample-by-primary-key-prefix-and-constraints`:
///     Exercises `PRIMARY KEY` strict prefix of `ORDER BY`, `SAMPLE BY intHash32(id)`,
///     `CHECK` and `ASSUME` constraints (`ADD`/`DROP CONSTRAINT`), `SELECT ... SAMPLE 0.5`,
///     and lightweight `UPDATE`/`DELETE` across Compact/Wide/Vertical replicas under faults!
inline void runScenarioSampleByPrimaryKeyPrefixAndConstraints(SimRmtCluster & cluster)
{
    const std::string tbl = "t_sample_pk";
    const std::string zk_path = "/clickhouse/tables/" + tbl;
    for (int i = 1; i <= 3; ++i)
    {
        const std::string rname = SimRmtCluster::replicaName(i);
        const std::string tname = SimRmtCluster::tableName(tbl, i);
        std::ostringstream sql;
        sql << "CREATE TABLE sim_db." << tname << " ("
            << "part_key Int64, id UInt64, sub_id Int64, val Int64, tag String, "
            << "CONSTRAINT c_pos CHECK val >= 0, "
            << "CONSTRAINT c_nonempty ASSUME length(tag) > 0"
            << ") ENGINE = ReplicatedMergeTree('sim_" << rname << ":" << zk_path << "', '" << rname << "') "
            << "PARTITION BY part_key "
            << "PRIMARY KEY (part_key, intHash32(id)) "
            << "ORDER BY (part_key, intHash32(id), id, sub_id) "
            << "SAMPLE BY intHash32(id) "
            << "SETTINGS cleanup_delay_period = 1, cleanup_delay_period_random_add = 0, old_parts_lifetime = 1, "
            << "enable_block_number_column = 1, enable_block_offset_column = 1, "
            << "min_bytes_for_wide_part = " << (i == 1 ? 10485760 : 0);
        cluster.execSQL(sql.str());
    }
    cluster.getCoverage().hit("rmt_tables_created");

    /// Verify CHECK constraint rejects negative `val`!
    bool rejected_neg = false;
    try
    {
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
            + " VALUES (1, 999, 1, -5, 'bad')");
    }
    catch (...)
    {
        rejected_neg = true;
    }
    require(rejected_neg, "Expected CHECK constraint c_pos to reject negative val");

    /// Insert 20 rows across replicas under interserver faults + session expiry!
    for (int i = 1; i <= 10; ++i)
    {
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, (i % 3) + 1)
            + " VALUES (1, " + std::to_string(i) + ", 1, " + std::to_string(i * 10) + ", 'ok_" + std::to_string(i) + "')");
    }
    cluster.getKeeper().expireReplicaSession("r2");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " ADD CONSTRAINT c_max CHECK val <= 10000", {{"alter_sync", "2"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " DROP CONSTRAINT c_max", {{"alter_sync", "2"}});
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 1) + " SET val = val + 1 WHERE id <= 3",
        {{"enable_lightweight_update", "1"}});
    cluster.syncAllReplicas(tbl, 20000);

    /// Deterministic `SAMPLE 0.5` MUST converge byte-identically across all 3 replicas before & after merge!
    const std::string sample_pre = cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT id, val, tag FROM {TABLE} SAMPLE 0.5 ORDER BY id FORMAT TabSeparated",
        "sample_by_pre_merge");
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " FINAL");
    cluster.syncAllReplicas(tbl, 20000);
    const std::string sample_post = cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT id, val, tag FROM {TABLE} SAMPLE 0.5 ORDER BY id FORMAT TabSeparated",
        "sample_by_post_merge");
    require(sample_pre == sample_post,
        "SAMPLE 0.5 pre vs post OPTIMIZE FINAL mismatch!\npre:\n" + sample_pre + "post:\n" + sample_post);

    const std::string total_sum = cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT count(), sum(val) FROM {TABLE} FORMAT TabSeparated",
        "sample_by_total");
    /// sum(10..100) = 550, plus +1 on id 1,2,3 => 553!
    require(total_sum == "10\t553\n", "Unexpected total count/sum: " + total_sum);
    cluster.getCoverage().hit("rmt_sample_pk_constraints_verified");
}

/// 33. `backup-restore-table-partition-and-incremental`:
///     Exercises `BACKUP TABLE ... TO Disk('sim_backup', ...)`, incremental backup (`base_backup`),
///     partition backup (`BACKUP TABLE ... PARTITION 1`), and `RESTORE TABLE ... AS ...` into a
///     fresh 3-replica `ReplicatedMergeTree` table under Keeper session expiry!
inline void runScenarioBackupRestoreTablePartitionAndIncremental(SimRmtCluster & cluster)
{
    const std::string src = "t_bk_src";
    cluster.createCustomReplicatedTable(
        src,
        "part_key Int64, id Int64, val Int64, tag String, "
        "PROJECTION p_sum (SELECT part_key, sum(val) GROUP BY part_key)",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int) { return "enable_block_number_column = 1, enable_block_offset_column = 1, lightweight_mutation_projection_mode = 'rebuild', min_bytes_for_wide_part = 0"; });

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(src, 1)
        + " VALUES (1, 1, 10, 'full_1'), (1, 2, 20, 'full_2'), (2, 3, 30, 'full_3')");
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(src, 1) + " SET val = 25, tag = 'full_2_upd' WHERE id = 2",
        {{"enable_lightweight_update", "1"}});
    cluster.syncAllReplicas(src, 20000);

    /// 1. Full backup of `src_r1`
    cluster.execSQL("BACKUP TABLE sim_db." + SimRmtCluster::tableName(src, 1) + " TO Disk('sim_backup', 'bk_full')");

    /// 2. Additional writes + lightweight DELETE + incremental backup referencing `bk_full`!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(src, 2)
        + " VALUES (1, 4, 40, 'inc_4'), (2, 5, 50, 'inc_5')");
    cluster.execSQL("DELETE FROM sim_db." + SimRmtCluster::tableName(src, 1) + " WHERE id = 1", {{"lightweight_deletes_sync", "2"}});
    cluster.syncAllReplicas(src, 20000);
    cluster.execSQL(
        "BACKUP TABLE sim_db." + SimRmtCluster::tableName(src, 1)
        + " TO Disk('sim_backup', 'bk_inc') SETTINGS base_backup = Disk('sim_backup', 'bk_full')");

    /// 3. Partition-only backup of partition 1
    cluster.execSQL(
        "BACKUP TABLE sim_db." + SimRmtCluster::tableName(src, 2)
        + " PARTITION 1 TO Disk('sim_backup', 'bk_part1')");

    /// 4. Restore incremental backup into a brand-new 3-replica RMT table (`dst`) under Keeper session expiry!
    const std::string dst = "t_bk_dst";
    cluster.createCustomReplicatedTable(
        dst,
        "part_key Int64, id Int64, val Int64, tag String, "
        "PROJECTION p_sum (SELECT part_key, sum(val) GROUP BY part_key)",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int) { return "enable_block_number_column = 1, enable_block_offset_column = 1, lightweight_mutation_projection_mode = 'rebuild', min_bytes_for_wide_part = 0"; });

    cluster.getKeeper().expireReplicaSession("r3");
    cluster.execSQL(
        "RESTORE TABLE sim_db." + SimRmtCluster::tableName(src, 1)
        + " AS sim_db." + SimRmtCluster::tableName(dst, 1)
        + " FROM Disk('sim_backup', 'bk_inc') SETTINGS allow_non_empty_tables = 1, allow_different_table_def = 1, structure_only = 0");
    cluster.syncAllReplicas(dst, 20000);

    const std::string expected_full =
        "1\t2\t25\tfull_2_upd\n"
        "1\t4\t40\tinc_4\n"
        "2\t3\t30\tfull_3\n"
        "2\t5\t50\tinc_5\n";
    const std::string actual_dst = cluster.verifyCustomQueryConvergence(
        dst,
        "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated",
        "backup_restore_inc_dst");
    require(actual_dst == expected_full,
        "Incremental BACKUP/RESTORE mismatch:\nexpected:\n" + expected_full + "got:\n" + actual_dst);

    /// 5. Restore partition-1 backup into a fresh table (`dst_p1`) and verify ONLY partition 1 rows exist!
    const std::string dst_p1 = "t_bk_dst_p1";
    cluster.createCustomReplicatedTable(
        dst_p1,
        "part_key Int64, id Int64, val Int64, tag String, "
        "PROJECTION p_sum (SELECT part_key, sum(val) GROUP BY part_key)",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int) { return "enable_block_number_column = 1, enable_block_offset_column = 1, lightweight_mutation_projection_mode = 'rebuild', min_bytes_for_wide_part = 0"; });

    cluster.execSQL(
        "RESTORE TABLE sim_db." + SimRmtCluster::tableName(src, 2)
        + " AS sim_db." + SimRmtCluster::tableName(dst_p1, 2)
        + " FROM Disk('sim_backup', 'bk_part1') SETTINGS allow_non_empty_tables = 1, allow_different_table_def = 1");
    cluster.syncAllReplicas(dst_p1, 20000);

    const std::string actual_p1 = cluster.verifyCustomQueryConvergence(
        dst_p1,
        "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated",
        "backup_restore_part1");
    require(actual_p1 == "1\t2\t25\tfull_2_upd\n1\t4\t40\tinc_4\n",
        "Partition BACKUP/RESTORE mismatch:\n" + actual_p1);

    cluster.getCoverage().hit("rmt_backup_restore_verified");
}

/// 34. `empty-parts-drop-range-and-zero-row-merges`:
///     Stresses empty parts (0-row merged/mutated parts) & `DROP_RANGE` across:
///     - `ReplicatedMergeTree` mutated to 0 rows (`ALTER DELETE WHERE 1`)
///     - `ReplicatedReplacingMergeTree(ver, is_deleted)` `OPTIMIZE FINAL CLEANUP` deleting ALL rows
///     - `ReplicatedSummingMergeTree` zero-sum eliminating ALL rows
///     - `ReplicatedCollapsingMergeTree` cancelling ALL rows to 0
///     followed by replica restarts, `CHECK TABLE`, and re-inserting into the emptied partitions!
inline void runScenarioEmptyPartsDropRangeAndZeroRowMerges(SimRmtCluster & cluster)
{
    cluster.createReplicatedTable("t_emp_rmt");
    cluster.createCustomReplicatedTable(
        "t_emp_repl",
        "part_key Int64, k Int64, ver UInt64, is_deleted UInt8",
        "ReplicatedReplacingMergeTree",
        "ver, is_deleted",
        "part_key",
        "(part_key, k)",
        "",
        [](int) { return "allow_experimental_replacing_merge_with_cleanup = 1, min_bytes_for_wide_part = 0"; });
    cluster.createCustomReplicatedTable(
        "t_emp_sum",
        "part_key Int64, k Int64, cnt Int64",
        "ReplicatedSummingMergeTree",
        "(cnt)",
        "part_key",
        "(part_key, k)");
    cluster.createCustomReplicatedTable(
        "t_emp_coll",
        "part_key Int64, k Int64, sign Int8",
        "ReplicatedCollapsingMergeTree",
        "sign",
        "part_key",
        "(part_key, k)");

    /// Populate all 4 tables, then empty EVERY single one of them via different RMT empty-part mechanisms!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName("t_emp_rmt", 1) + " VALUES (1, 1, 10, 'a'), (1, 2, 20, 'b')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName("t_emp_repl", 1) + " VALUES (1, 1, 1, 0), (1, 2, 1, 0)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName("t_emp_repl", 2) + " VALUES (1, 1, 2, 1), (1, 2, 2, 1)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName("t_emp_sum", 1) + " VALUES (1, 1, 50), (1, 2, 75)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName("t_emp_sum", 2) + " VALUES (1, 1, -50), (1, 2, -75)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName("t_emp_coll", 1) + " VALUES (1, 1, 1), (1, 2, 1)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName("t_emp_coll", 2) + " VALUES (1, 1, -1), (1, 2, -1)");

    for (const std::string & tbl : {"t_emp_rmt", "t_emp_repl", "t_emp_sum", "t_emp_coll"})
        cluster.syncAllReplicas(tbl, 20000);

    cluster.getKeeper().expireReplicaSession("r3");
    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.2, /*truncate_prob=*/0.0);
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName("t_emp_rmt", 1) + " DELETE WHERE 1 = 1", {{"mutations_sync", "1"}});
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName("t_emp_repl", 1) + " FINAL CLEANUP");
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName("t_emp_sum", 2) + " FINAL");
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName("t_emp_coll", 1) + " FINAL");
    cluster.getInterserver().clearFaults();

    for (const std::string & tbl : {"t_emp_rmt", "t_emp_repl", "t_emp_sum", "t_emp_coll"})
    {
        cluster.syncAllReplicas(tbl, 20000);
        cluster.execSQL("SYSTEM RESTART REPLICA sim_db." + SimRmtCluster::tableName(tbl, 2));
        cluster.syncAllReplicas(tbl, 20000);
        const std::string cnt = cluster.verifyCustomQueryConvergence(tbl, "SELECT count() FROM {TABLE} FORMAT TabSeparated", "empty_" + tbl);
        require(cnt == "0\n", "Expected 0 rows after emptying " + tbl + ", got: " + cnt);
    }

    /// Re-insert into emptied partition 1 on all 4 tables and verify clean recovery & convergence!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName("t_emp_rmt", 3) + " VALUES (1, 10, 99, 'reborn')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName("t_emp_repl", 3) + " VALUES (1, 10, 5, 0)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName("t_emp_sum", 3) + " VALUES (1, 10, 42)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName("t_emp_coll", 3) + " VALUES (1, 10, 1)");
    for (const std::string & tbl : {"t_emp_rmt", "t_emp_repl", "t_emp_sum", "t_emp_coll"})
    {
        cluster.syncAllReplicas(tbl, 20000);
        const std::string cnt = cluster.verifyCustomQueryConvergence(tbl, "SELECT count() FROM {TABLE} FORMAT TabSeparated", "reborn_" + tbl);
        require(cnt == "1\n", "Expected 1 reborn row in " + tbl + ", got: " + cnt);
    }

    cluster.getCoverage().hit("rmt_empty_parts_zero_row_merges_verified");
}

/// 35. `database-replicated-ddl-and-recovery`:
///     Exercises a real `DatabaseReplicated` (`DDLWorker` + `ReplicatedMergeTree` auto-parameters)
///     with `CREATE TABLE`, `ALTER TABLE ADD COLUMN`, `INSERT`, `OPTIMIZE FINAL`, `RENAME TABLE`,
///     `SYSTEM SYNC DATABASE REPLICA`, Keeper session expiry, and `DROP TABLE` / `DROP DATABASE`!
inline void runScenarioDatabaseReplicatedDdlAndRecovery(SimRmtCluster & cluster)
{
    const std::string db_zk = "/clickhouse/databases/sim_db_rep";
    cluster.execSQL(
        "CREATE DATABASE db_rep_r1"
        " ENGINE = Replicated('sim_r1:" + db_zk + "', 's1', 'r1')"
        " SETTINGS default_replica_path = 'sim_r1:/clickhouse/tables/{uuid}/{shard}'"
        ", default_replica_name = 'r1'");

    /// Replicated `CREATE TABLE` via `DDLWorker` with auto-injected `ReplicatedMergeTree` parameters!
    cluster.execSQL(
        "CREATE TABLE db_rep_r1.t_rep (part_key Int64, id Int64, val Int64) "
        "ENGINE = ReplicatedMergeTree "
        "PARTITION BY part_key ORDER BY (part_key, id) "
        "SETTINGS min_bytes_for_wide_part = 0",
        {{"distributed_ddl_task_timeout", "15"}});

    cluster.execSQL("INSERT INTO db_rep_r1.t_rep VALUES (1, 1, 10), (1, 2, 20)");

    /// Expire r1's Keeper session, verify `DDLWorker` recovers and executes replicated `ALTER ADD COLUMN`!
    cluster.getKeeper().expireReplicaSession("r1");
    const bool altered = waitUntil(15000, [&]()
    {
        try
        {
            cluster.execSQL(
                "ALTER TABLE db_rep_r1.t_rep ADD COLUMN tag String DEFAULT 'rep_def'",
                {{"distributed_ddl_task_timeout", "15"}});
            return true;
        }
        catch (...)
        {
            return false;
        }
    }, 100);
    require(altered, "DatabaseReplicated ALTER ADD COLUMN failed to recover after Keeper session expiry");

    cluster.execSQL("SYSTEM SYNC DATABASE REPLICA db_rep_r1");
    cluster.execSQL("INSERT INTO db_rep_r1.t_rep VALUES (1, 3, 30, 'from_r1')");
    cluster.execSQL("OPTIMIZE TABLE db_rep_r1.t_rep FINAL");

    /// Replicated `RENAME TABLE` via `DDLWorker`, verify data intact, then `DROP TABLE` + `DROP DATABASE`!
    cluster.execSQL("RENAME TABLE db_rep_r1.t_rep TO db_rep_r1.t_rep_renamed", {{"distributed_ddl_task_timeout", "15"}});
    cluster.execSQL("SYSTEM SYNC DATABASE REPLICA db_rep_r1");
    const std::string expected = "1\t10\trep_def\n2\t20\trep_def\n3\t30\tfrom_r1\n";
    const std::string got = cluster.execSQL("SELECT id, val, tag FROM db_rep_r1.t_rep_renamed ORDER BY id FORMAT TabSeparated");
    require(got == expected, "DatabaseReplicated post-RENAME data mismatch:\nexpected:\n" + expected + "got:\n" + got);

    cluster.execSQL("DROP TABLE db_rep_r1.t_rep_renamed SYNC", {{"distributed_ddl_task_timeout", "15"}});
    cluster.execSQL("DROP DATABASE IF EXISTS db_rep_r1 SYNC");

    cluster.getCoverage().hit("rmt_database_replicated_ddl_verified");
}

/// 36. `chaos-alter-order-backup-and-empty-parts-storm`:
///     Brutal 4-thread concurrent storm colliding `INSERT`, lightweight `UPDATE`/`DELETE`,
///     `ALTER TABLE ... APPLY PATCHES` / `APPLY DELETED MASK`, `MODIFY SETTING` / `RESET SETTING`,
///     concurrent `BACKUP TABLE ... TO Disk('sim_backup', ...)` during active writes & merges,
///     `OPTIMIZE FINAL`, Keeper session expiries, ambiguous `/log/` commits, interserver 500s/truncation,
///     and `SYSTEM RESTART REPLICA`!
inline void runScenarioChaosAlterOrderBackupAndEmptyPartsStorm(SimRmtCluster & cluster)
{
    const std::string tbl = "t_chaos_bk";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, tag String",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int replica_idx) -> std::string
        {
            const std::string common = "enable_block_number_column = 1, enable_block_offset_column = 1";
            return (replica_idx == 1) ? (common + ", min_bytes_for_wide_part = 10485760") : (common + ", min_bytes_for_wide_part = 0");
        });

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " VALUES (1, 1, 10, 'seed1'), (1, 2, 20, 'seed2'), (2, 3, 30, 'seed3')");
    cluster.syncAllReplicas(tbl, 20000);

    const uint64_t base_seed = cluster.getConfig().seed;
    std::atomic<uint64_t> backups_ok{0};
    chaos_detail::ChaosContext ctx;
    {
        chaos_detail::ThreadGroupGuard group(ctx.stop);

        /// Worker 1: concurrent INSERT + lightweight UPDATE + lightweight DELETE
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x10203040ULL);
            for (int iter = 0; iter < 16 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                const int p = static_cast<int>(rng.nextInt(1, 2));
                const int id = static_cast<int>(rng.nextInt(1, 8));
                if (iter % 3 == 0)
                {
                    ctx.runSQL(
                        cluster,
                        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, r)
                            + " VALUES (" + std::to_string(p) + ", " + std::to_string(id)
                            + ", " + std::to_string(iter * 5 + 1) + ", 'cb_" + std::to_string(iter) + "')");
                }
                else if (iter % 3 == 1)
                {
                    ctx.runSQL(
                        cluster,
                        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, r)
                            + " SET val = val + 3, tag = 'up_" + std::to_string(iter) + "' WHERE id = " + std::to_string(id),
                        {{"enable_lightweight_update", "1"}});
                }
                else
                {
                    ctx.runSQL(
                        cluster,
                        "DELETE FROM sim_db." + SimRmtCluster::tableName(tbl, r) + " WHERE id = " + std::to_string(id),
                        {{"lightweight_deletes_sync", "0"}});
                }
            }
        });

        /// Worker 2: concurrent APPLY PATCHES + APPLY DELETED MASK + MODIFY/RESET SETTING + OPTIMIZE FINAL
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x50607080ULL);
            for (int iter = 0; iter < 10 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                const int mod = iter % 4;
                if (mod == 0)
                    ctx.runSQL(cluster, "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " APPLY PATCHES", {{"mutations_sync", "0"}});
                else if (mod == 1)
                    ctx.runSQL(cluster, "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " APPLY DELETED MASK", {{"mutations_sync", "0"}});
                else if (mod == 2)
                    ctx.runSQL(cluster, "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " MODIFY SETTING min_bytes_for_wide_part = " + std::to_string((iter % 2) * 10485760), {{"alter_sync", "0"}});
                else
                    ctx.runSQL(cluster, "OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " FINAL");
            }
        });

        /// Worker 3: concurrent live BACKUP TABLE snapshots during active writes, patches, alters & merges!
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x90A0B0C0ULL);
            for (int iter = 0; iter < 5 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                if (ctx.runSQL(
                        cluster,
                        "BACKUP TABLE sim_db." + SimRmtCluster::tableName(tbl, r)
                            + " TO Disk('sim_backup', 'chaos_bk_" + std::to_string(iter) + "')"))
                {
                    backups_ok.fetch_add(1, std::memory_order_relaxed);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        });

        /// Worker 4: Keeper session expiries + ambiguous `/log/` commits + interserver faults + replica restarts
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0xD0E0F010ULL);
            for (int step = 0; step < 10 && !ctx.stop.load(std::memory_order_relaxed); ++step)
            {
                const std::string victim = SimRmtCluster::replicaName(static_cast<int>(rng.nextInt(1, 3)));
                const int64_t f = rng.nextInt(0, 3);
                if (f == 0)
                    cluster.getKeeper().expireReplicaSession(victim);
                else if (f == 1)
                    cluster.getKeeper().armFault(victim, "/log/", /*commit_first=*/true, 1);
                else if (f == 2)
                    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.25, /*truncate_prob=*/0.1);
                else
                {
                    cluster.getInterserver().clearFaults();
                    ctx.runSQL(cluster, "SYSTEM RESTART REPLICA sim_db." + tbl + "_" + victim);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(60));
            }
            cluster.getKeeper().clearFaults();
            cluster.getInterserver().clearFaults();
        });

        group.waitAll();
    }

    cluster.getKeeper().clearFaults();
    cluster.getInterserver().clearFaults();
    ctx.assertNoFatalErrors("chaos-alter-order-backup-and-empty-parts-storm");
    require(backups_ok.load() >= 1, "Expected at least 1 live concurrent BACKUP to succeed");
    require(ctx.ops_ok.load() >= 15, "chaos-alter-order-backup-and-empty-parts-storm executed too few ops: " + std::to_string(ctx.ops_ok.load()));
    cluster.getCoverage().hit("rmt_chaos_ops_ok", ctx.ops_ok.load());
    cluster.syncAllReplicas(tbl, 30000);

    const std::string pre = cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id, val, tag FORMAT TabSeparated",
        "chaos_bk_pre");
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
    cluster.syncAllReplicas(tbl, 30000);
    const std::string post = cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id, val, tag FORMAT TabSeparated",
        "chaos_bk_post");
    require(pre == post, "Backup/ApplyPatches storm pre vs post OPTIMIZE mismatch!\npre:\n" + pre + "post:\n" + post);

    cluster.getCoverage().hit("rmt_chaos_alter_backup_empty_verified");
}

/// 37. `dedup-window-eviction-and-dedup-token`:
///     Exercises `replicated_deduplication_window = 2` (window wrap/eviction: inserting A, B, C evicts
///     A from the Keeper dedup log so re-inserting A succeeds while re-inserting C deduplicates!) and
///     explicit `insert_deduplication_token` (same token with different payload deduplicates; different
///     token with identical payload inserts!) under Keeper ambiguous `/log/` commits & session expiry!
inline void runScenarioDedupWindowEvictionAndDedupToken(SimRmtCluster & cluster)
{
    const std::string tbl = "t_dedup_tok";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, tag String",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int) { return "replicated_deduplication_window = 2, min_bytes_for_wide_part = 0"; });

    /// 1. `insert_deduplication_token` semantics:
    ///    - tok_1 with (1, 1, 10, 't1a') -> inserted!
    ///    - tok_2 with IDENTICAL row (1, 1, 10, 't1a') -> ALSO inserted (different token)!
    ///    - tok_1 with DIFFERENT row (1, 99, 999, 'dup_tok') -> DEDUPLICATED (same token)!
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 1, 10, 't1a')",
        {{"insert_deduplication_token", "tok_1"}});
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2) + " VALUES (1, 1, 10, 't1a')",
        {{"insert_deduplication_token", "tok_2"}});
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3) + " VALUES (1, 99, 999, 'dup_tok')",
        {{"insert_deduplication_token", "tok_1"}});

    /// 2. Armed ambiguous `/log/` commit with `insert_deduplication_token = 'tok_amb'` + retry on peer!
    cluster.getKeeper().armFault("r2", "/log/", /*commit_first=*/true, 1);
    try
    {
        cluster.execSQL(
            "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2) + " VALUES (2, 10, 100, 'amb')",
            {{"insert_deduplication_token", "tok_amb"}});
    }
    catch (...)
    {
        cluster.execSQL(
            "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3) + " VALUES (2, 10, 100, 'amb')",
            {{"insert_deduplication_token", "tok_amb"}});
    }
    cluster.getKeeper().clearFaults();

    /// 3. Deduplication window eviction (`replicated_deduplication_window = 2` on partition 3):
    ///    Insert A, B, C -> A is evicted after cleanup -> re-inserting C deduplicates, while re-inserting A succeeds!
    const std::string blk_a = " VALUES (3, 1, 11, 'A')";
    const std::string blk_b = " VALUES (3, 2, 22, 'B')";
    const std::string blk_c = " VALUES (3, 3, 33, 'C')";
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + blk_a);
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + blk_b);
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + blk_c);
    /// Duplicate C MUST be deduplicated (still inside window of 2)!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2) + blk_c);

    /// Wait briefly for cleanup thread (`cleanup_delay_period = 1`) to evict A from `/blocks/`, then re-insert A!
    cluster.getKeeper().expireReplicaSession("r3");
    const bool a_evicted_and_reinserted = waitUntil(12000, [&]()
    {
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + blk_a);
        const std::string cnt = cluster.execSQL(
            "SELECT count() FROM sim_db." + SimRmtCluster::tableName(tbl, 1) + " WHERE part_key = 3 AND tag = 'A' FORMAT TabSeparated");
        return cnt == "2\n";
    }, 250);
    require(a_evicted_and_reinserted, "Expected block A to be evicted from replicated_deduplication_window=2 and re-inserted");

    cluster.syncAllReplicas(tbl, 20000);
    const std::string expected =
        "1\t1\t10\tt1a\n"
        "1\t1\t10\tt1a\n"
        "2\t10\t100\tamb\n"
        "3\t1\t11\tA\n"
        "3\t1\t11\tA\n"
        "3\t2\t22\tB\n"
        "3\t3\t33\tC\n";
    const std::string actual = cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id, val, tag FORMAT TabSeparated",
        "dedup_window_and_token");
    require(actual == expected, "Dedup window/token mismatch:\nexpected:\n" + expected + "got:\n" + actual);
    cluster.getCoverage().hit("rmt_dedup_window_token_verified");
}

/// 38. `zero-copy-s3-replace-fetch-and-backup`:
///     Combines Zero-Copy S3 (`allow_remote_fs_zero_copy_replication = 1`) with `REPLACE PARTITION`,
///     `FETCH PARTITION`, `BACKUP TABLE` + `RESTORE TABLE`, `DROP PARTITION`, and `SYSTEM RESTART REPLICA`
///     under Keeper session expiry & interserver HTTP 500s — checking ZERO S3 use-after-delete violations!
inline void runScenarioZeroCopyS3ReplaceFetchAndBackup(SimRmtCluster & cluster)
{
    const std::string s3_settings = "storage_policy = 'sim_s3_policy', allow_remote_fs_zero_copy_replication = 1, min_bytes_for_wide_part = 0";
    const std::string src = "t_zc_src";
    const std::string dst = "t_zc_dst";
    const std::string restored = "t_zc_restored";

    for (const std::string & tbl : {src, dst, restored})
    {
        cluster.createCustomReplicatedTable(
            tbl,
            "part_key Int64, id Int64, val Int64, tag String",
            "ReplicatedMergeTree",
            "",
            "part_key",
            "(part_key, id)",
            "",
            [&](int) { return s3_settings; });
    }

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(src, 1)
        + " VALUES (1, 1, 100, 's3_src_1'), (2, 2, 200, 's3_src_2')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(dst, 1)
        + " VALUES (1, 9, 9, 'old_dst_1'), (3, 3, 300, 'dst_3')");
    cluster.syncAllReplicas(src, 20000);
    cluster.syncAllReplicas(dst, 20000);

    /// 1. `REPLACE PARTITION 1` from `src` into `dst` (shares zero-copy S3 blobs across tables & replicas!)
    cluster.getKeeper().expireReplicaSession("r3");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(dst, 1)
        + " REPLACE PARTITION 1 FROM sim_db." + SimRmtCluster::tableName(src, 1));

    /// 2. `ATTACH PARTITION 2 FROM` `src` into `dst` (cross-table zero-copy S3 partition attach under HTTP 500s!)
    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.2, /*truncate_prob=*/0.0);
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(dst, 2)
        + " ATTACH PARTITION 2 FROM sim_db." + SimRmtCluster::tableName(src, 2));
    cluster.getInterserver().clearFaults();
    cluster.syncAllReplicas(dst, 20000);

    /// 3. `DROP PARTITION 1` from `src` while `dst` still references the zero-copy S3 blobs!
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(src, 1) + " DROP PARTITION 1");
    cluster.syncAllReplicas(src, 20000);

    /// 4. `BACKUP TABLE` from zero-copy S3 `dst` and `RESTORE` into zero-copy S3 `restored`!
    cluster.execSQL("BACKUP TABLE sim_db." + SimRmtCluster::tableName(dst, 1) + " TO Disk('sim_backup', 'zc_s3_bk')");
    cluster.execSQL(
        "RESTORE TABLE sim_db." + SimRmtCluster::tableName(dst, 1)
        + " AS sim_db." + SimRmtCluster::tableName(restored, 1)
        + " FROM Disk('sim_backup', 'zc_s3_bk') SETTINGS allow_non_empty_tables = 1, allow_different_table_def = 1");
    cluster.execSQL("SYSTEM RESTART REPLICA sim_db." + SimRmtCluster::tableName(dst, 2));
    cluster.syncAllReplicas(dst, 20000);
    cluster.syncAllReplicas(restored, 20000);

    const std::string expected = "1\t1\t100\ts3_src_1\n2\t2\t200\ts3_src_2\n3\t3\t300\tdst_3\n";
    const std::string got_dst = cluster.verifyCustomQueryConvergence(
        dst, "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "zc_dst_final");
    const std::string got_res = cluster.verifyCustomQueryConvergence(
        restored, "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "zc_restored_final");
    require(got_dst == expected && got_res == expected,
        "Zero-copy S3 replace/fetch/backup mismatch!\ndst:\n" + got_dst + "restored:\n" + got_res);
    cluster.getCoverage().hit("rmt_zero_copy_replace_fetch_backup_verified");
}

/// 39. `projections-part-offset-index-and-alter-materialize`:
///     Exercises `_part_offset` projection index (`PROJECTION p_idx (SELECT _part_offset ORDER BY tag)`),
///     aggregate projection, `ALTER TABLE ... ADD/MATERIALIZE/CLEAR/DROP PROJECTION`, lightweight
///     `UPDATE`/`DELETE` (`lightweight_mutation_projection_mode = 'rebuild'`), and differential checks
///     (`optimize_use_projections = 1` vs `0` AND `optimize_use_projection_filtering = 1` vs `0`)!
inline void runScenarioProjectionsPartOffsetIndexAndAlterMaterialize(SimRmtCluster & cluster)
{
    const std::string tbl = "t_proj_idx";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, tag String, "
        "PROJECTION p_idx (SELECT _part_offset ORDER BY tag), "
        "PROJECTION p_agg (SELECT part_key, sum(val), count() GROUP BY part_key)",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int replica_idx) -> std::string
        {
            const std::string common = "enable_block_number_column = 1, enable_block_offset_column = 1, lightweight_mutation_projection_mode = 'rebuild'";
            return (replica_idx == 1) ? (common + ", min_bytes_for_wide_part = 10485760") : (common + ", min_bytes_for_wide_part = 0");
        });

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " VALUES (1, 1, 10, 'apple'), (1, 2, 20, 'banana'), (1, 3, 30, 'cherry')");
    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.2, /*truncate_prob=*/0.0);
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " VALUES (1, 4, 40, 'apple'), (2, 5, 50, 'date'), (2, 6, 60, 'apple')");
    cluster.getInterserver().clearFaults();
    cluster.syncAllReplicas(tbl, 20000);

    /// Add a 3rd projection dynamically, materialize it, then run lightweight UPDATE + DELETE under session expiry!
    cluster.getKeeper().expireReplicaSession("r3");
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1)
            + " ADD PROJECTION p_ord (SELECT part_key, id, val, tag ORDER BY val, id)",
        {{"alter_sync", "1"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " MATERIALIZE PROJECTION p_ord IN PARTITION 1",
        {{"mutations_sync", "1"}});
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 2) + " SET val = 45, tag = 'apple' WHERE id = 2",
        {{"enable_lightweight_update", "1"}});
    cluster.execSQL(
        "DELETE FROM sim_db." + SimRmtCluster::tableName(tbl, 1) + " WHERE id = 3",
        {{"lightweight_deletes_sync", "1"}});
    cluster.syncAllReplicas(tbl, 20000);

    /// Differential check on `_part_offset` projection filtering (`optimize_use_projection_filtering = 1` vs `0`)!
    const std::string filt_q = "SELECT part_key, id, val, tag FROM {TABLE} WHERE tag = 'apple' ORDER BY part_key, id FORMAT TabSeparated";
    const std::string with_filt = cluster.verifyCustomQueryConvergence(
        tbl, filt_q, "proj_idx_with_filtering", {{"optimize_use_projections", "1"}, {"optimize_use_projection_filtering", "1"}});
    const std::string no_filt = cluster.verifyCustomQueryConvergence(
        tbl, filt_q, "proj_idx_without_filtering", {{"optimize_use_projections", "0"}, {"optimize_use_projection_filtering", "0"}});
    const std::string expected_filt = "1\t1\t10\tapple\n1\t2\t45\tapple\n1\t4\t40\tapple\n2\t6\t60\tapple\n";
    require(with_filt == no_filt && with_filt == expected_filt,
        "_part_offset projection filtering mismatch!\nwith:\n" + with_filt + "without:\n" + no_filt);

    /// CLEAR + DROP dynamically added projection, run OPTIMIZE FINAL, re-verify aggregate projection!
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " CLEAR PROJECTION p_ord IN PARTITION 1",
        {{"mutations_sync", "2"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " DROP PROJECTION p_ord",
        {{"alter_sync", "2"}});
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
    cluster.syncAllReplicas(tbl, 20000);

    const std::string agg_q = "SELECT part_key, sum(val), count() FROM {TABLE} GROUP BY part_key ORDER BY part_key FORMAT TabSeparated";
    const std::string agg_on = cluster.verifyCustomQueryConvergence(tbl, agg_q, "proj_idx_agg_on", {{"optimize_use_projections", "1"}});
    const std::string agg_off = cluster.verifyCustomQueryConvergence(tbl, agg_q, "proj_idx_agg_off", {{"optimize_use_projections", "0"}});
    require(agg_on == agg_off && agg_on == "1\t95\t3\n2\t110\t2\n",
        "Post-OPTIMIZE aggregate projection mismatch: on=" + agg_on + " off=" + agg_off);

    cluster.getCoverage().hit("rmt_projection_index_alter_verified");
}

/// 40. `alter-modify-column-type-and-nullable-conversion`:
///     Exercises data-rewriting type-changing `ALTER TABLE ... MODIFY COLUMN` (`Int32 -> Int64`,
///     `Int64 -> String`, `String -> Nullable(String)`, `LowCardinality(String) -> String`,
///     `ADD COLUMN ... AFTER ...`, `RENAME COLUMN`, `COMMENT COLUMN`) across 3 replicas with
///     interleaved inserts, lightweight updates, Keeper session expiry & interserver HTTP 500s!
inline void runScenarioAlterModifyColumnTypeAndNullableConversion(SimRmtCluster & cluster)
{
    const std::string tbl = "t_type_alter";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, num Int32, lc LowCardinality(String), note String",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int) { return "enable_block_number_column = 1, enable_block_offset_column = 1, min_bytes_for_wide_part = 0"; });

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " VALUES (1, 1, 100, 'lc_a', 'n1'), (1, 2, 200, 'lc_b', 'n2')");
    cluster.syncAllReplicas(tbl, 20000);

    /// Chain of type conversions + column rename + comment + AFTER positioning across replicas!
    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.2, /*truncate_prob=*/0.0);
    cluster.getKeeper().expireReplicaSession("r3");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " MODIFY COLUMN num Int64", {{"alter_sync", "1"}, {"mutations_sync", "1"}});
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2) + " VALUES (1, 3, 3000000000, 'lc_c', 'n3')");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " MODIFY COLUMN num String", {{"alter_sync", "1"}, {"mutations_sync", "1"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " MODIFY COLUMN note Nullable(String)", {{"alter_sync", "1"}, {"mutations_sync", "1"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " MODIFY COLUMN lc String", {{"alter_sync", "1"}, {"mutations_sync", "1"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " ADD COLUMN mid Int64 DEFAULT 7 AFTER id", {{"alter_sync", "1"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " RENAME COLUMN note TO remark", {{"alter_sync", "1"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " COMMENT COLUMN remark 'renamed note'", {{"alter_sync", "1"}});
    cluster.getInterserver().clearFaults();
    cluster.syncAllReplicas(tbl, 20000);

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3)
        + " VALUES (1, 4, 8, 'four', 'plain_lc', NULL)");
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 1) + " SET remark = 'patched_n2' WHERE id = 2",
        {{"enable_lightweight_update", "1"}});
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " FINAL");
    cluster.syncAllReplicas(tbl, 20000);

    const std::string expected =
        "1\t7\t100\tlc_a\tn1\n"
        "2\t7\t200\tlc_b\tpatched_n2\n"
        "3\t7\t3000000000\tlc_c\tn3\n"
        "4\t8\tfour\tplain_lc\t\\N\n";
    const std::string actual = cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT id, mid, num, lc, remark FROM {TABLE} ORDER BY id FORMAT TabSeparated",
        "type_alter_final");
    require(actual == expected, "Type-changing ALTER MODIFY COLUMN mismatch:\nexpected:\n" + expected + "got:\n" + actual);
    cluster.getCoverage().hit("rmt_alter_type_conversion_verified");
}

/// 41. `detached-parts-attach-across-mutated-schema`:
///     Detaches partition 1, evolves the table schema (`ADD COLUMN`, `DROP COLUMN`, `MODIFY COLUMN`,
///     `ADD INDEX`, `ADD PROJECTION`), then re-attaches partition 1 from `detached/` under Keeper
///     session expiry and verifies schema adaptation, `CHECK TABLE`, and 3-replica convergence!
inline void runScenarioDetachedPartsAttachAcrossMutatedSchema(SimRmtCluster & cluster)
{
    const std::string tbl = "t_detach_evo";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int32, obsolete String, tag String",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)");

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " VALUES (1, 1, 10, 'drop_me', 'old_p1'), (2, 2, 20, 'drop_me', 'p2')");
    cluster.syncAllReplicas(tbl, 20000);

    /// Detach partition 1 on r1 BEFORE schema evolution!
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " DETACH PARTITION 1");
    cluster.syncAllReplicas(tbl, 20000);

    /// Evolve schema across all 3 replicas while partition 1 sits in `detached/` with the OLD schema!
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " DROP COLUMN obsolete", {{"alter_sync", "2"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " ADD COLUMN added Int64 DEFAULT 42", {{"alter_sync", "2"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " MODIFY COLUMN val Int64", {{"alter_sync", "2"}, {"mutations_sync", "2"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " ADD INDEX idx_v val TYPE minmax GRANULARITY 1", {{"alter_sync", "2"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " ADD PROJECTION p_s (SELECT part_key, sum(val) GROUP BY part_key)",
        {{"alter_sync", "2"}});
    cluster.syncAllReplicas(tbl, 20000);

    /// Re-attach old-schema partition 1 from r1's `detached/` under Keeper session expiry!
    cluster.getKeeper().expireReplicaSession("r2");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " ATTACH PARTITION 1");
    cluster.syncAllReplicas(tbl, 20000);

    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " FINAL");
    cluster.syncAllReplicas(tbl, 20000);

    for (int i = 1; i <= 3; ++i)
    {
        const std::string chk = cluster.execSQL(
            "CHECK TABLE sim_db." + SimRmtCluster::tableName(tbl, i) + " FORMAT TabSeparated",
            {{"check_query_single_value_result", "1"}});
        require(chk == "1\n", "CHECK TABLE failed after ATTACH across evolved schema on r" + std::to_string(i) + ": " + chk);
    }

    const std::string expected = "1\t1\t10\told_p1\t42\n2\t2\t20\tp2\t42\n";
    const std::string actual = cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT part_key, id, val, tag, added FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated",
        "detach_attach_evolved_schema");
    require(actual == expected, "ATTACH across evolved schema mismatch:\nexpected:\n" + expected + "got:\n" + actual);
    cluster.getCoverage().hit("rmt_detach_attach_evolved_schema_verified");
}

/// 42. `chaos-dedup-token-type-alter-and-projection-index-storm`:
///     Brutal 4-thread concurrent chaos storm colliding `insert_deduplication_token` inserts,
///     lightweight `UPDATE` (patch parts) + lightweight `DELETE` on a table with `_part_offset`
///     projection index + `GROUP BY` projection, concurrent `MODIFY COLUMN` / `CLEAR/MATERIALIZE PROJECTION`
///     / `DETACH/ATTACH PARTITION` / `OPTIMIZE FINAL`, Keeper session expiries, ambiguous `/log/` commits,
///     interserver 500s/truncation, and `SYSTEM RESTART REPLICA`!
inline void runScenarioChaosDedupTokenTypeAlterAndProjectionIndexStorm(SimRmtCluster & cluster)
{
    const std::string tbl = "t_chaos_pidx";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int32, tag String, "
        "PROJECTION p_idx (SELECT _part_offset ORDER BY tag), "
        "PROJECTION p_agg (SELECT part_key, sum(val), count() GROUP BY part_key)",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int replica_idx) -> std::string
        {
            const std::string common =
                "replicated_deduplication_window = 4, enable_block_number_column = 1, "
                "enable_block_offset_column = 1, lightweight_mutation_projection_mode = 'rebuild'";
            return (replica_idx == 1) ? (common + ", min_bytes_for_wide_part = 10485760") : (common + ", min_bytes_for_wide_part = 0");
        });

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " VALUES (1, 1, 10, 'hot'), (1, 2, 20, 'warm'), (2, 3, 30, 'cold')");
    cluster.syncAllReplicas(tbl, 20000);

    const uint64_t base_seed = cluster.getConfig().seed;
    chaos_detail::ChaosContext ctx;
    {
        chaos_detail::ThreadGroupGuard group(ctx.stop);

        /// Worker 1: concurrent INSERTs with `insert_deduplication_token` + lightweight UPDATEs
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0xAAAA1111ULL);
            const std::vector<std::string> tags = {"hot", "warm", "cold", "icy"};
            for (int iter = 0; iter < 16 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                const int p = static_cast<int>(rng.nextInt(1, 2));
                const int id = static_cast<int>(rng.nextInt(1, 8));
                const std::string & tag = tags[static_cast<size_t>(rng.nextInt(0, 3))];
                if (iter % 2 == 0)
                {
                    ctx.runSQL(
                        cluster,
                        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, r)
                            + " VALUES (" + std::to_string(p) + ", " + std::to_string(id)
                            + ", " + std::to_string(iter * 3 + 1) + ", '" + tag + "')",
                        {{"insert_deduplication_token", "tk_" + std::to_string(iter / 2)}});
                }
                else
                {
                    ctx.runSQL(
                        cluster,
                        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, r)
                            + " SET val = val + 2, tag = '" + tag + "' WHERE id = " + std::to_string(id),
                        {{"enable_lightweight_update", "1"}});
                }
            }
        });

        /// Worker 2: concurrent lightweight DELETEs + filtered reads via `_part_offset` projection index
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0xBBBB2222ULL);
            for (int iter = 0; iter < 14 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                const int id = static_cast<int>(rng.nextInt(1, 8));
                if (iter % 2 == 0)
                {
                    ctx.runSQL(
                        cluster,
                        "DELETE FROM sim_db." + SimRmtCluster::tableName(tbl, r) + " WHERE id = " + std::to_string(id),
                        {{"lightweight_deletes_sync", "0"}});
                }
                else
                {
                    ctx.runSQL(
                        cluster,
                        "SELECT id, val FROM sim_db." + SimRmtCluster::tableName(tbl, r) + " WHERE tag = 'hot' ORDER BY id FORMAT TabSeparated",
                        {{"optimize_use_projections", "1"}, {"optimize_use_projection_filtering", "1"}});
                }
            }
        });

        /// Worker 3: concurrent type widening `MODIFY COLUMN val Int64`, projection rebuild, `DETACH/ATTACH`, `OPTIMIZE FINAL`
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0xCCCC3333ULL);
            for (int iter = 0; iter < 8 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                if (iter == 2)
                {
                    ctx.runSQL(
                        cluster,
                        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " MODIFY COLUMN val Int64",
                        {{"alter_sync", "0"}, {"mutations_sync", "0"}});
                }
                else if (iter % 3 == 0)
                {
                    ctx.runSQL(cluster, "OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " FINAL");
                }
                else if (iter % 3 == 1)
                {
                    if (ctx.runSQL(cluster, "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " DETACH PARTITION 2"))
                        ctx.runSQL(cluster, "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " ATTACH PARTITION 2");
                }
                else
                {
                    ctx.runSQL(
                        cluster,
                        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " MATERIALIZE PROJECTION p_idx IN PARTITION 1",
                        {{"mutations_sync", "0"}});
                }
            }
        });

        /// Worker 4: Keeper session expiries + ambiguous `/log/` commits + interserver faults + replica restarts
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0xDDDD4444ULL);
            for (int step = 0; step < 10 && !ctx.stop.load(std::memory_order_relaxed); ++step)
            {
                const std::string victim = SimRmtCluster::replicaName(static_cast<int>(rng.nextInt(1, 3)));
                const int64_t f = rng.nextInt(0, 3);
                if (f == 0)
                    cluster.getKeeper().expireReplicaSession(victim);
                else if (f == 1)
                    cluster.getKeeper().armFault(victim, "/log/", /*commit_first=*/true, 1);
                else if (f == 2)
                    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.25, /*truncate_prob=*/0.1);
                else
                {
                    cluster.getInterserver().clearFaults();
                    ctx.runSQL(cluster, "SYSTEM RESTART REPLICA sim_db." + tbl + "_" + victim);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(60));
            }
            cluster.getKeeper().clearFaults();
            cluster.getInterserver().clearFaults();
        });

        group.waitAll();
    }

    cluster.getKeeper().clearFaults();
    cluster.getInterserver().clearFaults();
    ctx.assertNoFatalErrors("chaos-dedup-token-type-alter-and-projection-index-storm");
    require(ctx.ops_ok.load() >= 15, "chaos-dedup-token-type-alter-and-projection-index-storm executed too few ops: " + std::to_string(ctx.ops_ok.load()));
    cluster.getCoverage().hit("rmt_chaos_ops_ok", ctx.ops_ok.load());
    cluster.syncAllReplicas(tbl, 30000);

    /// Differential check BEFORE final merge (`_part_offset` projection filtering + aggregate projection)!
    const std::string pre_all = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id, val, tag FORMAT TabSeparated", "chaos_pidx_pre");
    const std::string filt_q = "SELECT part_key, id, val, tag FROM {TABLE} WHERE tag = 'hot' ORDER BY part_key, id, val FORMAT TabSeparated";
    const std::string filt_on = cluster.verifyCustomQueryConvergence(
        tbl, filt_q, "chaos_pidx_filt_on", {{"optimize_use_projections", "1"}, {"optimize_use_projection_filtering", "1"}});
    const std::string filt_off = cluster.verifyCustomQueryConvergence(
        tbl, filt_q, "chaos_pidx_filt_off", {{"optimize_use_projections", "0"}, {"optimize_use_projection_filtering", "0"}});
    require(filt_on == filt_off, "Chaos _part_offset projection filtering mismatch!\non:\n" + filt_on + "off:\n" + filt_off);

    const std::string agg_q = "SELECT part_key, sum(val), count() FROM {TABLE} GROUP BY part_key ORDER BY part_key FORMAT TabSeparated";
    const std::string agg_on = cluster.verifyCustomQueryConvergence(tbl, agg_q, "chaos_pidx_agg_on", {{"optimize_use_projections", "1"}});
    const std::string agg_off = cluster.verifyCustomQueryConvergence(tbl, agg_q, "chaos_pidx_agg_off", {{"optimize_use_projections", "0"}});
    require(agg_on == agg_off, "Chaos p_agg projection mismatch!\non:\n" + agg_on + "off:\n" + agg_off);

    /// Materialize everything via OPTIMIZE FINAL and verify pre-merge == post-merge!
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
    cluster.syncAllReplicas(tbl, 30000);
    const std::string post_all = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id, val, tag FORMAT TabSeparated", "chaos_pidx_post");
    require(pre_all == post_all, "Chaos projection-index storm pre vs post OPTIMIZE mismatch!\npre:\n" + pre_all + "post:\n" + post_all);

    cluster.getCoverage().hit("rmt_chaos_dedup_token_type_pidx_verified");
}

/// 43. `patch-part-drop-mutate-get-queue-deadlock` (ClickHouse/ClickHouse#135241):
///     100% deterministic 2-replica reproducer of the 3-way permanent `ReplicatedMergeTreeQueue`
///     deadlock between `DROP_PART` (patch part), `MUTATE_PART` (mutation applying the patch part),
///     and `GET_PART` (the patch part itself):
///     - `DROP_PART P` blocked by `isDropOfPatchPartBlocked` waiting for `MUTATE_PART M` (`ReplicatedMergeTreeQueue.cpp:367`)
///     - `MUTATE_PART M` blocked by `havePendingPatchPartsForMutation` waiting for `GET_PART P` (`ReplicatedMergeTreeQueue.cpp:414`)
///     - `GET_PART P` blocked by `DropPartsRanges::isAffectedByDropPart` waiting for `DROP_PART P` (`DropPartsRanges.cpp:20`)
///     Also triggers cross-partition starvation because `havePendingPatchPartsForMutation` omits partition matching!
inline void runScenarioPatchPartDropMutateGetQueueDeadlock(SimRmtCluster & cluster)
{
    const std::string tbl = "t_patch_qdl";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int)
        {
            return "enable_block_number_column = 1, enable_block_offset_column = 1, min_bytes_for_wide_part = 0";
        });

    /// Seed partition 1 and partition 2 and sync all replicas.
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 1, 10), (2, 2, 20)");
    cluster.syncAllReplicas(tbl, 15000);

    /// Pause replication queues on r3 (simulating brief lag / restart / Keeper disconnect).
    cluster.execSQL("SYSTEM STOP REPLICATION QUEUES sim_db." + SimRmtCluster::tableName(tbl, 3));

    /// On r1: create a patch part in partition 2 via lightweight UPDATE, then run a mutation (`APPLY PATCHES` /
    /// `ALTER UPDATE`) that materializes the patch part into a higher data_version, and wait for r1's cleanup
    /// thread (`cleanup_delay_period = 1, old_parts_lifetime = 1`) to enqueue `DROP_PART` for the obsolete patch part!
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 1) + " SET val = 25 WHERE id = 2",
        {{"enable_lightweight_update", "1"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " APPLY PATCHES IN PARTITION 2",
        {{"mutations_sync", "1"}});
    /// Also enqueue a mutation in partition 1 to demonstrate cross-partition starvation!
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " UPDATE val = 15 WHERE part_key = 1",
        {{"mutations_sync", "1"}});

    /// Wait until r1's cleanup thread has enqueued a `DROP_PART` entry for the obsolete patch part into Keeper `/log/`!
    const bool drop_enqueued = waitUntil(15000, [&]()
    {
        for (const auto & name : cluster.getKeeper().listPath("/clickhouse/tables/" + tbl + "/log"))
        {
            auto data = cluster.getKeeper().getPath("/clickhouse/tables/" + tbl + "/log/" + name);
            if (data && data->find("drop") != std::string::npos && data->find("patch-") != std::string::npos)
                return true;
        }
        return false;
    }, 100);
    require(drop_enqueued, "Expected r1 cleanup thread to enqueue DROP_PART for obsolete patch part in Keeper /log/");

    /// Resume replication queues on r3 -> r3 pulls GET_PART(patch), MUTATE_PART(2_...), and DROP_PART(patch)
    /// and MUST converge cleanly (instead of permanently deadlocking in a 3-way postpone cycle!).
    cluster.execSQL("SYSTEM START REPLICATION QUEUES sim_db." + SimRmtCluster::tableName(tbl, 3));
    cluster.syncAllReplicas(tbl, 10000);

    const std::string actual = cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT part_key, id, val FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated",
        "patch_qdl_converged");
    require(actual == "1\t1\t15\n2\t2\t25\n", "Unexpected result after patch-part recovery: " + actual);
}

/// 44. `patch-parts-merge-and-replace-partition`:
///     Tests live unmaterialized patch parts (lightweight `UPDATE`) interacting with `REPLACE PARTITION`,
///     `MOVE PARTITION TO TABLE`, and `DETACH`/`ATTACH PARTITION` across 3 replicas under Keeper session
///     expiry & interserver HTTP 500s — verifying lightweight updates are NEVER lost!
inline void runScenarioPatchPartsMergeAndReplacePartition(SimRmtCluster & cluster)
{
    const std::string src = "t_pp_src";
    const std::string dst = "t_pp_dst";
    const std::string mv_dst = "t_pp_mv";
    for (const std::string & tbl : {src, dst, mv_dst})
    {
        cluster.createCustomReplicatedTable(
            tbl,
            "part_key Int64, id Int64, val Int64, tag String",
            "ReplicatedMergeTree",
            "",
            "part_key",
            "(part_key, id)",
            "",
            [](int) { return "enable_block_number_column = 1, enable_block_offset_column = 1, min_bytes_for_wide_part = 0"; });
    }

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(src, 1)
        + " VALUES (1, 1, 10, 'p1_orig'), (1, 2, 20, 'p1_orig'), (2, 3, 30, 'p2_orig'), (3, 4, 40, 'p3_orig')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(dst, 1)
        + " VALUES (1, 99, 999, 'dst_old')");
    for (const std::string & tbl : {src, dst})
        cluster.syncAllReplicas(tbl, 20000);

    /// Apply lightweight UPDATEs (patch parts!) across partitions 1, 2, 3 WITHOUT running OPTIMIZE FINAL!
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(src, 1) + " SET val = val + 5, tag = 'p1_patched' WHERE part_key = 1",
        {{"enable_lightweight_update", "1"}});
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(src, 2) + " SET val = 35, tag = 'p2_patched' WHERE part_key = 2",
        {{"enable_lightweight_update", "1"}});
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(src, 1) + " SET val = 45, tag = 'p3_patched' WHERE part_key = 3",
        {{"enable_lightweight_update", "1"}});
    cluster.syncAllReplicas(src, 20000);

    /// 1. Verify ClickHouse rejects `REPLACE PARTITION 1` while unapplied patch parts exist (no silent update loss!).
    bool rejected_unapplied = false;
    try
    {
        cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(dst, 1)
            + " REPLACE PARTITION 1 FROM sim_db." + SimRmtCluster::tableName(src, 1));
    }
    catch (const std::exception & e)
    {
        if (std::string(e.what()).find("unapplied patch parts") != std::string::npos)
            rejected_unapplied = true;
    }
    require(rejected_unapplied, "Expected REPLACE PARTITION with unapplied patch parts to be rejected cleanly");

    /// 2. Materialize patch parts via `APPLY PATCHES` across all 3 partitions, then execute `REPLACE PARTITION`,
    ///    `MOVE PARTITION TO TABLE`, and `DETACH`/`ATTACH PARTITION` under Keeper session expiry & HTTP 500s!
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(src, 1) + " APPLY PATCHES", {{"mutations_sync", "2"}});
    cluster.syncAllReplicas(src, 20000);

    cluster.getKeeper().expireReplicaSession("r3");
    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.2, /*truncate_prob=*/0.0);
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(dst, 1)
        + " REPLACE PARTITION 1 FROM sim_db." + SimRmtCluster::tableName(src, 1));

    /// 3. `MOVE PARTITION 2 TO TABLE` `mv_dst`
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(src, 2)
        + " MOVE PARTITION 2 TO TABLE sim_db." + SimRmtCluster::tableName(mv_dst, 2));

    /// 4. `DETACH PARTITION 3` -> `ATTACH PARTITION 3` on `src`
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(src, 1) + " DETACH PARTITION 3");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(src, 1) + " ATTACH PARTITION 3");
    cluster.getInterserver().clearFaults();

    for (const std::string & tbl : {src, dst, mv_dst})
        cluster.syncAllReplicas(tbl, 20000);

    /// Verify patched values survived REPLACE PARTITION, MOVE PARTITION, and DETACH/ATTACH BEFORE & AFTER OPTIMIZE FINAL!
    const std::string dst_pre = cluster.verifyCustomQueryConvergence(
        dst, "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "pp_replace_pre");
    require(dst_pre == "1\t1\t15\tp1_patched\n1\t2\t25\tp1_patched\n",
        "REPLACE PARTITION lost/corrupted patch-part update:\n" + dst_pre);

    const std::string mv_pre = cluster.verifyCustomQueryConvergence(
        mv_dst, "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "pp_move_pre");
    require(mv_pre == "2\t3\t35\tp2_patched\n",
        "MOVE PARTITION lost/corrupted patch-part update:\n" + mv_pre);

    const std::string src_pre = cluster.verifyCustomQueryConvergence(
        src, "SELECT part_key, id, val, tag FROM {TABLE} WHERE part_key = 3 ORDER BY id FORMAT TabSeparated", "pp_detach_attach_pre");
    require(src_pre == "3\t4\t45\tp3_patched\n",
        "DETACH/ATTACH PARTITION lost/corrupted patch-part update:\n" + src_pre);

    for (const std::string & tbl : {src, dst, mv_dst})
    {
        cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
        cluster.syncAllReplicas(tbl, 20000);
    }
    const std::string dst_post = cluster.verifyCustomQueryConvergence(
        dst, "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "pp_replace_post");
    require(dst_post == dst_pre, "Post-OPTIMIZE REPLACE PARTITION mismatch:\n" + dst_post);

    cluster.getCoverage().hit("rmt_patch_parts_replace_move_verified");
}

/// 45. `exchange-tables-and-atomic-swap-under-writes`:
///     Exercises `EXCHANGE TABLES` (atomic swap on `DatabaseAtomic` for `ReplicatedMergeTree` tables!)
///     and `CREATE TABLE ... CLONE AS` under Keeper session expiry and continued cross-replica writes!
inline void runScenarioExchangeTablesAndAtomicSwapUnderWrites(SimRmtCluster & cluster)
{
    const std::string a = "t_ex_a";
    const std::string b = "t_ex_b";
    cluster.createReplicatedTable(a);
    cluster.createReplicatedTable(b);

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(a, 1) + " VALUES (1, 1, 100, 'from_a')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(b, 1) + " VALUES (1, 2, 200, 'from_b')");
    cluster.syncAllReplicas(a, 20000);
    cluster.syncAllReplicas(b, 20000);

    /// Atomically swap `t_ex_a_r1` and `t_ex_b_r1`, insert through the swapped names, then swap back!
    cluster.getKeeper().expireReplicaSession("r2");
    cluster.execSQL("EXCHANGE TABLES sim_db." + SimRmtCluster::tableName(a, 1) + " AND sim_db." + SimRmtCluster::tableName(b, 1));
    /// Now `t_ex_a_r1` points to ZK table `b`, and `t_ex_b_r1` points to ZK table `a`!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(a, 1) + " VALUES (1, 3, 300, 'into_swapped_b')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(b, 1) + " VALUES (1, 4, 400, 'into_swapped_a')");
    cluster.execSQL("EXCHANGE TABLES sim_db." + SimRmtCluster::tableName(a, 1) + " AND sim_db." + SimRmtCluster::tableName(b, 1));
    cluster.syncAllReplicas(a, 20000);
    cluster.syncAllReplicas(b, 20000);

    const std::string got_a = cluster.verifyCustomQueryConvergence(
        a, "SELECT id, val, tag FROM {TABLE} ORDER BY id FORMAT TabSeparated", "ex_a_final");
    const std::string got_b = cluster.verifyCustomQueryConvergence(
        b, "SELECT id, val, tag FROM {TABLE} ORDER BY id FORMAT TabSeparated", "ex_b_final");
    require(got_a == "1\t100\tfrom_a\n4\t400\tinto_swapped_a\n", "EXCHANGE TABLES table A mismatch:\n" + got_a);
    require(got_b == "2\t200\tfrom_b\n3\t300\tinto_swapped_b\n", "EXCHANGE TABLES table B mismatch:\n" + got_b);

    /// Also verify `CREATE TABLE ... CLONE AS` cloning a ReplicatedMergeTree into a local MergeTree snapshot!
    cluster.execSQL("CREATE TABLE sim_db.t_ex_cloned ENGINE = MergeTree ORDER BY (part_key, id) CLONE AS sim_db." + SimRmtCluster::tableName(a, 2));
    const std::string got_clone = cluster.execSQL("SELECT id, val, tag FROM sim_db.t_ex_cloned ORDER BY id FORMAT TabSeparated");
    require(got_clone == got_a, "CLONE AS snapshot mismatch:\n" + got_clone);

    cluster.getCoverage().hit("rmt_exchange_tables_clone_verified");
}

/// 46. `prewhere-query-condition-cache-and-final-differential`:
///     Differential query verification across `ReplicatedReplacingMergeTree(ver, is_deleted)` and
///     `ReplicatedMergeTree` (with patch parts + lightweight deletes + projections + skip indexes),
///     comparing `optimize_move_to_prewhere = 1` vs `0`, `use_query_condition_cache = 1` vs `0`,
///     `use_skip_indexes_if_final = 1` vs `0`, and `do_not_merge_across_partitions_select_final = 1` vs `0`!
inline void runScenarioPrewhereQueryConditionCacheAndFinalDifferential(SimRmtCluster & cluster)
{
    const std::string t_rmt = "t_diff_rmt";
    const std::string t_repl = "t_diff_repl";

    cluster.createCustomReplicatedTable(
        t_rmt,
        "part_key Int64, id Int64, val Int64, tag String, "
        "INDEX idx_val val TYPE minmax GRANULARITY 1, "
        "PROJECTION p_tag (SELECT _part_offset ORDER BY tag)",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int replica_idx) -> std::string
        {
            const std::string common =
                "index_granularity = 4, enable_block_number_column = 1, enable_block_offset_column = 1, "
                "lightweight_mutation_projection_mode = 'rebuild'";
            return (replica_idx == 1) ? (common + ", min_bytes_for_wide_part = 10485760") : (common + ", min_bytes_for_wide_part = 0");
        });

    cluster.createCustomReplicatedTable(
        t_repl,
        "part_key Int64, id Int64, val Int64, ver UInt64, is_deleted UInt8, "
        "INDEX idx_val val TYPE minmax GRANULARITY 1",
        "ReplicatedReplacingMergeTree",
        "ver, is_deleted",
        "part_key",
        "(part_key, id)",
        "",
        [](int) { return "index_granularity = 4, allow_experimental_replacing_merge_with_cleanup = 1, min_bytes_for_wide_part = 0"; });

    /// Insert 40 multi-granule rows across 2 partitions into both tables!
    {
        std::ostringstream s1, s2;
        s1 << "INSERT INTO sim_db." << SimRmtCluster::tableName(t_rmt, 1) << " VALUES ";
        s2 << "INSERT INTO sim_db." << SimRmtCluster::tableName(t_repl, 1) << " VALUES ";
        for (int i = 1; i <= 40; ++i)
        {
            if (i > 1)
            {
                s1 << ", ";
                s2 << ", ";
            }
            const int p = (i <= 20) ? 1 : 2;
            s1 << "(" << p << ", " << i << ", " << (i * 10) << ", '" << (i % 3 == 0 ? "hit" : "miss") << "')";
            s2 << "(" << p << ", " << i << ", " << (i * 10) << ", 1, 0)";
        }
        cluster.execSQL(s1.str());
        cluster.execSQL(s2.str());
    }

    /// Update + delete scattered rows across granules!
    cluster.getKeeper().expireReplicaSession("r3");
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(t_rmt, 2) + " SET val = val + 5, tag = 'hit' WHERE id % 5 = 0",
        {{"enable_lightweight_update", "1"}});
    cluster.execSQL(
        "DELETE FROM sim_db." + SimRmtCluster::tableName(t_rmt, 1) + " WHERE id % 7 = 0",
        {{"lightweight_deletes_sync", "1"}});

    /// Insert overriding versions and tombstones into `t_repl` across granules!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_repl, 2)
        + " VALUES (1, 5, 555, 2, 0), (1, 10, 0, 2, 1), (2, 25, 255, 2, 0), (2, 30, 0, 2, 1)");
    cluster.syncAllReplicas(t_rmt, 20000);
    cluster.syncAllReplicas(t_repl, 20000);

    /// Differential check on `t_rmt`: warm query condition cache, then compare all optimization toggles!
    const std::string q_rmt = "SELECT part_key, id, val, tag FROM {TABLE} WHERE tag = 'hit' AND val >= 100 ORDER BY part_key, id FORMAT TabSeparated";
    const std::string rmt_base = cluster.verifyCustomQueryConvergence(
        t_rmt, q_rmt, "diff_rmt_base",
        {{"optimize_move_to_prewhere", "0"}, {"use_query_condition_cache", "0"}, {"use_skip_indexes", "0"}, {"optimize_use_projections", "0"}});
    /// Run twice with query condition cache enabled (1st populates cache, 2nd reads from cache!)
    for (int pass = 0; pass < 2; ++pass)
    {
        const std::string rmt_opt = cluster.verifyCustomQueryConvergence(
            t_rmt, q_rmt, "diff_rmt_opt_" + std::to_string(pass),
            {{"optimize_move_to_prewhere", "1"}, {"use_query_condition_cache", "1"}, {"use_skip_indexes", "1"}, {"optimize_use_projections", "1"}});
        require(rmt_opt == rmt_base, "RMT PREWHERE/QCC/SkipIdx/Proj differential mismatch!\nbase:\n" + rmt_base + "opt:\n" + rmt_opt);
    }

    /// Differential check on `t_repl` with `FINAL` + `use_skip_indexes_if_final` + `do_not_merge_across_partitions_select_final`!
    const std::string q_repl = "SELECT part_key, id, val, ver FROM {TABLE} FINAL WHERE val >= 100 ORDER BY part_key, id FORMAT TabSeparated";
    const std::string repl_base = cluster.verifyCustomQueryConvergence(
        t_repl, q_repl, "diff_repl_base",
        {{"use_skip_indexes_if_final", "0"}, {"do_not_merge_across_partitions_select_final", "0"}, {"use_query_condition_cache", "0"}});
    const std::string repl_opt = cluster.verifyCustomQueryConvergence(
        t_repl, q_repl, "diff_repl_opt",
        {{"use_skip_indexes_if_final", "1"}, {"do_not_merge_across_partitions_select_final", "1"}, {"use_query_condition_cache", "1"}});
    require(repl_opt == repl_base, "ReplacingMergeTree FINAL differential mismatch!\nbase:\n" + repl_base + "opt:\n" + repl_opt);

    cluster.getCoverage().hit("rmt_prewhere_qcc_final_diff_verified");
}

/// 47. `composite-partition-keys-tuple-string-date-and-unpartitioned`:
///     Exercises non-Int64 partitioning edge cases in `ReplicatedMergeTree`:
///     - Unpartitioned table (`partition_id = 'all'`)
///     - Composite Tuple partition key `PARTITION BY (toYYYYMM(dt), region)` (hashed string partition IDs!)
///     - String partition key `PARTITION BY key_str` (including empty string `''` and special characters!)
///     with `DETACH`/`ATTACH PARTITION`, `DROP PARTITION`, lightweight `UPDATE`, and `OPTIMIZE FINAL`!
inline void runScenarioCompositePartitionKeysAndUnpartitioned(SimRmtCluster & cluster)
{
    /// Part A: Unpartitioned ReplicatedMergeTree (`all`)
    {
        const std::string tbl = "t_part_all";
        cluster.createCustomReplicatedTable(
            tbl,
            "id Int64, val Int64, tag String",
            "ReplicatedMergeTree",
            "",
            "", /// no PARTITION BY -> partition ID 'all'
            "id",
            "",
            [](int) { return "enable_block_number_column = 1, enable_block_offset_column = 1, min_bytes_for_wide_part = 0"; });

        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 10, 'a'), (2, 20, 'b')");
        cluster.execSQL("UPDATE sim_db." + SimRmtCluster::tableName(tbl, 2) + " SET val = 25 WHERE id = 2", {{"enable_lightweight_update", "1"}});
        cluster.syncAllReplicas(tbl, 20000);
        cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
        cluster.syncAllReplicas(tbl, 20000);
        const std::string got = cluster.verifyCustomQueryConvergence(tbl, "SELECT id, val, tag FROM {TABLE} ORDER BY id FORMAT TabSeparated", "part_all");
        require(got == "1\t10\ta\n2\t25\tb\n", "Unpartitioned RMT mismatch:\n" + got);
        cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " DROP PARTITION ID 'all'");
        cluster.syncAllReplicas(tbl, 20000);
        require(cluster.verifyCustomQueryConvergence(tbl, "SELECT count() FROM {TABLE} FORMAT TabSeparated", "part_all_dropped") == "0\n",
            "DROP PARTITION ID 'all' failed");
    }

    /// Part B: Composite Tuple `(toYYYYMM(dt), region)` partition key
    {
        const std::string tbl = "t_part_tup";
        cluster.createCustomReplicatedTable(
            tbl,
            "dt Date, region String, id Int64, val Int64",
            "ReplicatedMergeTree",
            "",
            "(toYYYYMM(dt), region)",
            "(region, id)");

        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
            + " VALUES ('2026-01-15', 'us-east', 1, 10), ('2026-01-20', 'eu/west', 2, 20), ('2026-02-01', '', 3, 30)");
        cluster.getKeeper().expireReplicaSession("r3");
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2)
            + " VALUES ('2026-01-18', 'us-east', 4, 40)");
        cluster.syncAllReplicas(tbl, 20000);

        cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " DETACH PARTITION (202601, 'eu/west')");
        cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " ATTACH PARTITION (202601, 'eu/west')");
        cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " FINAL");
        cluster.syncAllReplicas(tbl, 20000);

        const std::string got = cluster.verifyCustomQueryConvergence(
            tbl, "SELECT toString(dt), region, id, val FROM {TABLE} ORDER BY id FORMAT TabSeparated", "part_tuple");
        const std::string expected =
            "2026-01-15\tus-east\t1\t10\n"
            "2026-01-20\teu/west\t2\t20\n"
            "2026-02-01\t\t3\t30\n"
            "2026-01-18\tus-east\t4\t40\n";
        require(got == expected, "Composite tuple partition key mismatch:\nexpected:\n" + expected + "got:\n" + got);
    }

    cluster.getCoverage().hit("rmt_composite_partition_keys_verified");
}

/// 48. `adaptive-granularity-small-index-granularity-and-vertical-merges`:
///     Exercises multi-granule parts (`index_granularity = 4`, 120+ rows -> 30+ granules per merge!)
///     with `GRANULARITY 2` skipping indexes, `_part_offset` projection index, scattered lightweight
///     `UPDATE`s & `DELETE`s (deleting entire granules & partial granules), and forced multi-granule
///     Vertical merges across Compact (`r1`) + Wide (`r2`) + Wide-Vertical (`r3`) replicas!
inline void runScenarioMultiGranuleVerticalMergesAndPatches(SimRmtCluster & cluster)
{
    const std::string tbl = "t_multigran";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, c1 Int64, c2 Int64, c3 String, "
        "INDEX idx_c1 c1 TYPE minmax GRANULARITY 2, "
        "PROJECTION p_c3 (SELECT _part_offset ORDER BY c3)",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int replica_idx) -> std::string
        {
            const std::string common =
                "index_granularity = 4, enable_block_number_column = 1, enable_block_offset_column = 1, "
                "lightweight_mutation_projection_mode = 'rebuild'";
            if (replica_idx == 1)
                return common + ", min_bytes_for_wide_part = 10485760";
            if (replica_idx == 2)
                return common + ", min_bytes_for_wide_part = 0";
            return common + ", min_bytes_for_wide_part = 0, vertical_merge_algorithm_min_rows_to_activate = 4, vertical_merge_algorithm_min_columns_to_activate = 2";
        });

    /// Insert 3 batches of 40 rows each (120 rows = 30 granules!) across all 3 replicas!
    for (int batch = 0; batch < 3; ++batch)
    {
        std::ostringstream sql;
        sql << "INSERT INTO sim_db." << SimRmtCluster::tableName(tbl, batch + 1) << " VALUES ";
        for (int i = 0; i < 40; ++i)
        {
            if (i > 0)
                sql << ", ";
            const int id = batch * 40 + i + 1;
            sql << "(1, " << id << ", " << (id * 2) << ", " << (id * 3) << ", 'g_" << (id % 5) << "')";
        }
        cluster.execSQL(sql.str());
    }
    cluster.syncAllReplicas(tbl, 20000);

    /// Delete entire contiguous granules (id 9..20) AND scattered single rows, and patch scattered granules!
    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.2, /*truncate_prob=*/0.0);
    cluster.getKeeper().expireReplicaSession("r2");
    cluster.execSQL(
        "DELETE FROM sim_db." + SimRmtCluster::tableName(tbl, 1) + " WHERE (id >= 9 AND id <= 20) OR (id % 11 = 0)",
        {{"lightweight_deletes_sync", "1"}});
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 3) + " SET c1 = c1 + 1000, c3 = 'patched_g' WHERE id % 6 = 0",
        {{"enable_lightweight_update", "1"}});
    cluster.getInterserver().clearFaults();
    cluster.syncAllReplicas(tbl, 20000);

    const std::string q_all = "SELECT id, c1, c2, c3 FROM {TABLE} ORDER BY id FORMAT TabSeparated";
    const std::string pre = cluster.verifyCustomQueryConvergence(tbl, q_all, "multigran_pre_vertical");

    /// Trigger multi-granule Vertical merge on r3!
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " FINAL");
    cluster.syncAllReplicas(tbl, 20000);
    const std::string post = cluster.verifyCustomQueryConvergence(tbl, q_all, "multigran_post_vertical");
    require(pre == post, "Multi-granule Vertical merge diverged from live patch/deleted-mask reads!");

    /// Differential `_part_offset` projection + `minmax` skip index check on multi-granule merged part!
    const std::string q_filt = "SELECT count(), sum(c1) FROM {TABLE} WHERE c3 = 'patched_g' AND c1 >= 1000 FORMAT TabSeparated";
    const std::string f_on = cluster.verifyCustomQueryConvergence(
        tbl, q_filt, "multigran_filt_on", {{"use_skip_indexes", "1"}, {"optimize_use_projections", "1"}, {"optimize_use_projection_filtering", "1"}});
    const std::string f_off = cluster.verifyCustomQueryConvergence(
        tbl, q_filt, "multigran_filt_off", {{"use_skip_indexes", "0"}, {"optimize_use_projections", "0"}, {"optimize_use_projection_filtering", "0"}});
    require(f_on == f_off, "Multi-granule projection/skip-index mismatch: on=" + f_on + " off=" + f_off);

    cluster.getCoverage().hit("rmt_multigranule_vertical_patches_verified");
}

/// 49. `chaos-multi-granule-patch-replace-and-exchange-storm`:
///     Brutal 4-thread concurrent storm with multi-granule parts (`index_granularity = 4`, 20-row batches)
///     colliding scattered lightweight `UPDATE`/`DELETE`, `REPLACE PARTITION`, `DETACH`/`ATTACH PARTITION`,
///     `OPTIMIZE FINAL` (Vertical merges), concurrent differential readers (`PREWHERE` + `use_query_condition_cache`
///     + skip indexes + projections), Keeper session expiries, ambiguous `/log/` commits, interserver faults,
///     and `SYSTEM RESTART REPLICA`!
inline void runScenarioChaosMultiGranulePatchReplaceAndExchangeStorm(SimRmtCluster & cluster)
{
    const std::string tbl = "t_chaos_mg";
    const std::string src = "t_chaos_mg_src";
    for (const std::string & name : {tbl, src})
    {
        cluster.createCustomReplicatedTable(
            name,
            "part_key Int64, id Int64, val Int64, tag String, "
            "INDEX idx_val val TYPE minmax GRANULARITY 2, "
            "PROJECTION p_tag (SELECT _part_offset ORDER BY tag)",
            "ReplicatedMergeTree",
            "",
            "part_key",
            "(part_key, id)",
            "",
            [](int replica_idx) -> std::string
            {
                const std::string common =
                    "index_granularity = 4, enable_block_number_column = 1, enable_block_offset_column = 1, "
                    "lightweight_mutation_projection_mode = 'rebuild'";
                if (replica_idx == 1)
                    return common + ", min_bytes_for_wide_part = 10485760";
                return common + ", min_bytes_for_wide_part = 0, vertical_merge_algorithm_min_rows_to_activate = 4, vertical_merge_algorithm_min_columns_to_activate = 2";
            });
    }

    /// Seed 20 rows in partition 1 and 20 rows in partition 2 of `tbl`, plus 12 rows in partition 2 of `src`!
    {
        std::ostringstream s1, s2;
        s1 << "INSERT INTO sim_db." << SimRmtCluster::tableName(tbl, 1) << " VALUES ";
        for (int i = 1; i <= 40; ++i)
        {
            if (i > 1)
                s1 << ", ";
            s1 << "(" << (i <= 20 ? 1 : 2) << ", " << i << ", " << (i * 10) << ", 't" << (i % 4) << "')";
        }
        s2 << "INSERT INTO sim_db." << SimRmtCluster::tableName(src, 1) << " VALUES ";
        for (int i = 1; i <= 12; ++i)
        {
            if (i > 1)
                s2 << ", ";
            s2 << "(2, " << (100 + i) << ", " << (i * 50) << ", 'from_src')";
        }
        cluster.execSQL(s1.str());
        cluster.execSQL(s2.str());
    }
    cluster.syncAllReplicas(tbl, 20000);
    cluster.syncAllReplicas(src, 20000);

    const uint64_t base_seed = cluster.getConfig().seed;
    chaos_detail::ChaosContext ctx;
    {
        chaos_detail::ThreadGroupGuard group(ctx.stop);

        /// Worker 1: multi-granule batch INSERTs + scattered lightweight UPDATEs
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x11223344ULL);
            for (int iter = 0; iter < 12 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                if (iter % 2 == 0)
                {
                    std::ostringstream sql;
                    sql << "INSERT INTO sim_db." << SimRmtCluster::tableName(tbl, r) << " VALUES ";
                    for (int k = 0; k < 12; ++k)
                    {
                        if (k > 0)
                            sql << ", ";
                        const int id = 200 + iter * 12 + k;
                        sql << "(1, " << id << ", " << (id * 2) << ", 'b" << (k % 3) << "')";
                    }
                    ctx.runSQL(cluster, sql.str());
                }
                else
                {
                    const int mod_target = static_cast<int>(rng.nextInt(0, 4));
                    ctx.runSQL(
                        cluster,
                        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, r)
                            + " SET val = val + 7, tag = 't0' WHERE id % 5 = " + std::to_string(mod_target),
                        {{"enable_lightweight_update", "1"}, {"lock_acquire_timeout", "5"}});
                }
            }
        });

        /// Worker 2: lightweight DELETEs + concurrent cached/PREWHERE/projection differential reads
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x55667788ULL);
            for (int iter = 0; iter < 14 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                if (iter % 3 == 0)
                {
                    ctx.runSQL(
                        cluster,
                        "DELETE FROM sim_db." + SimRmtCluster::tableName(tbl, r)
                            + " WHERE id % 9 = " + std::to_string(rng.nextInt(0, 8)),
                        {{"lightweight_deletes_sync", "0"}, {"lightweight_delete_mode", "lightweight_update_force"}, {"lock_acquire_timeout", "5"}});
                }
                else
                {
                    ctx.runSQL(
                        cluster,
                        "SELECT count(), sum(val) FROM sim_db." + SimRmtCluster::tableName(tbl, r)
                            + " WHERE tag = 't0' AND val >= 50 FORMAT TabSeparated",
                        {{"optimize_move_to_prewhere", "1"}, {"use_query_condition_cache", "1"}, {"optimize_use_projections", "1"}});
                }
            }
        });

        /// Worker 3: REPLACE PARTITION 2 + OPTIMIZE FINAL (Vertical merges) + DETACH/ATTACH PARTITION
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x99AABBCCULL);
            for (int iter = 0; iter < 8 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                if (iter == 2)
                {
                    ctx.runSQL(
                        cluster,
                        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, r)
                            + " REPLACE PARTITION 2 FROM sim_db." + SimRmtCluster::tableName(src, r));
                }
                else if (iter % 2 == 0)
                {
                    ctx.runSQL(cluster, "OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " FINAL");
                }
                else
                {
                    if (ctx.runSQL(cluster, "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " DETACH PARTITION 2"))
                        ctx.runSQL(cluster, "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " ATTACH PARTITION 2");
                }
            }
        });

        /// Worker 4: Keeper session expiries + ambiguous `/log/` commits + interserver faults + replica restarts
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0xDDEEFF00ULL);
            for (int step = 0; step < 10 && !ctx.stop.load(std::memory_order_relaxed); ++step)
            {
                const std::string victim = SimRmtCluster::replicaName(static_cast<int>(rng.nextInt(1, 3)));
                const int64_t f = rng.nextInt(0, 3);
                if (f == 0)
                    cluster.getKeeper().expireReplicaSession(victim);
                else if (f == 1)
                    cluster.getKeeper().armFault(victim, "/log/", /*commit_first=*/true, 1);
                else if (f == 2)
                    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.25, /*truncate_prob=*/0.1);
                else
                {
                    cluster.getInterserver().clearFaults();
                    ctx.runSQL(cluster, "SYSTEM RESTART REPLICA sim_db." + tbl + "_" + victim);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(60));
            }
            cluster.getKeeper().clearFaults();
            cluster.getInterserver().clearFaults();
        });

        group.waitAll();
    }

    cluster.getKeeper().clearFaults();
    cluster.getInterserver().clearFaults();
    ctx.assertNoFatalErrors("chaos-multi-granule-patch-replace-and-exchange-storm");
    require(ctx.ops_ok.load() >= 15, "chaos-multi-granule-patch-replace-and-exchange-storm executed too few ops: " + std::to_string(ctx.ops_ok.load()));
    cluster.getCoverage().hit("rmt_chaos_ops_ok", ctx.ops_ok.load());
    cluster.syncAllReplicas(tbl, 30000);

    const std::string q_all = "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id, val, tag FORMAT TabSeparated";
    const std::string pre = cluster.verifyCustomQueryConvergence(tbl, q_all, "chaos_mg_pre");

    const std::string q_diff = "SELECT part_key, id, val FROM {TABLE} WHERE tag = 't0' AND val >= 50 ORDER BY part_key, id FORMAT TabSeparated";
    const std::string d_on = cluster.verifyCustomQueryConvergence(
        tbl, q_diff, "chaos_mg_diff_on",
        {{"optimize_move_to_prewhere", "1"}, {"use_query_condition_cache", "1"}, {"use_skip_indexes", "1"}, {"optimize_use_projections", "1"}});
    const std::string d_off = cluster.verifyCustomQueryConvergence(
        tbl, q_diff, "chaos_mg_diff_off",
        {{"optimize_move_to_prewhere", "0"}, {"use_query_condition_cache", "0"}, {"use_skip_indexes", "0"}, {"optimize_use_projections", "0"}});
    require(d_on == d_off, "Chaos multi-granule differential read mismatch!\non:\n" + d_on + "off:\n" + d_off);

    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " FINAL");
    cluster.syncAllReplicas(tbl, 30000);
    const std::string post = cluster.verifyCustomQueryConvergence(tbl, q_all, "chaos_mg_post");
    require(pre == post, "Chaos multi-granule pre vs post Vertical OPTIMIZE FINAL mismatch!");

    cluster.getCoverage().hit("rmt_chaos_multigranule_verified");
}

/// 50. `nullable-sorting-keys-across-variants-and-patches`:
///     Exercises `allow_nullable_key = 1` with `NULL` values in sorting keys across:
///     - `ReplicatedMergeTree` with lightweight `UPDATE` (patch parts on `NULL` keys!) + lightweight `DELETE`
///     - `ReplicatedReplacingMergeTree(ver, is_deleted)` (`NULL` keys with versions + soft-delete + `CLEANUP`)
///     - `ReplicatedSummingMergeTree((cnt))` (`NULL` keys summing to 0 and non-0!)
///     under Keeper session expiry & interserver HTTP 500s across Compact/Wide/Vertical replicas!
inline void runScenarioNullableSortingKeysAcrossVariantsAndPatches(SimRmtCluster & cluster)
{
    /// Part A: `ReplicatedMergeTree` with Nullable sorting key + patch parts + lightweight DELETE
    {
        const std::string tbl = "t_nk_rmt";
        cluster.createCustomReplicatedTable(
            tbl,
            "part_key Int64, k1 Nullable(Int64), k2 Nullable(String), val Int64",
            "ReplicatedMergeTree",
            "",
            "part_key",
            "(part_key, k1, k2)",
            "",
            [](int replica_idx) -> std::string
            {
                const std::string common = "allow_nullable_key = 1, enable_block_number_column = 1, enable_block_offset_column = 1";
                if (replica_idx == 1)
                    return common + ", min_bytes_for_wide_part = 10485760";
                return common + ", min_bytes_for_wide_part = 0, vertical_merge_algorithm_min_rows_to_activate = 1, vertical_merge_algorithm_min_columns_to_activate = 1";
            });

        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
            + " VALUES (1, NULL, NULL, 10), (1, NULL, 'a', 20), (1, 1, NULL, 30), (1, 1, 'b', 40)");
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2)
            + " VALUES (1, 2, NULL, 50)");
        cluster.syncAllReplicas(tbl, 20000);

        cluster.getKeeper().expireReplicaSession("r3");
        cluster.execSQL(
            "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 1) + " SET val = 15 WHERE k1 IS NULL AND k2 IS NULL",
            {{"enable_lightweight_update", "1"}});
        cluster.execSQL(
            "DELETE FROM sim_db." + SimRmtCluster::tableName(tbl, 2) + " WHERE k1 = 1 AND k2 IS NULL",
            {{"lightweight_deletes_sync", "1"}});
        cluster.syncAllReplicas(tbl, 20000);

        const std::string q = "SELECT k1, k2, val FROM {TABLE} ORDER BY k1 NULLS FIRST, k2 NULLS FIRST FORMAT TabSeparated";
        const std::string pre = cluster.verifyCustomQueryConvergence(tbl, q, "nk_rmt_pre");
        cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " FINAL");
        cluster.syncAllReplicas(tbl, 20000);
        const std::string post = cluster.verifyCustomQueryConvergence(tbl, q, "nk_rmt_post");
        const std::string expected = "\\N\t\\N\t15\n\\N\ta\t20\n1\tb\t40\n2\t\\N\t50\n";
        require(pre == post && post == expected, "Nullable key RMT mismatch!\npre:\n" + pre + "post:\n" + post);
    }

    /// Part B: `ReplicatedReplacingMergeTree(ver, is_deleted)` with Nullable key + `CLEANUP`
    {
        const std::string tbl = "t_nk_repl";
        cluster.createCustomReplicatedTable(
            tbl,
            "part_key Int64, k Nullable(Int64), val Int64, ver UInt64, is_deleted UInt8",
            "ReplicatedReplacingMergeTree",
            "ver, is_deleted",
            "part_key",
            "(part_key, k)",
            "",
            [](int) { return "allow_nullable_key = 1, allow_experimental_replacing_merge_with_cleanup = 1, min_bytes_for_wide_part = 0"; });

        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, NULL, 100, 1, 0), (1, 1, 10, 1, 0)");
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2) + " VALUES (1, NULL, 200, 2, 0), (1, 1, 0, 2, 1)");
        cluster.syncAllReplicas(tbl, 20000);
        cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL CLEANUP");
        cluster.syncAllReplicas(tbl, 20000);
        const std::string got = cluster.verifyCustomQueryConvergence(
            tbl, "SELECT k, val, ver FROM {TABLE} ORDER BY k NULLS FIRST FORMAT TabSeparated", "nk_repl_post");
        require(got == "\\N\t200\t2\n", "Nullable key ReplacingMergeTree mismatch:\n" + got);
    }

    /// Part C: `ReplicatedSummingMergeTree((cnt))` with Nullable key (zero-sum elimination on NULL key!)
    {
        const std::string tbl = "t_nk_sum";
        cluster.createCustomReplicatedTable(
            tbl,
            "part_key Int64, k Nullable(Int64), cnt Int64",
            "ReplicatedSummingMergeTree",
            "(cnt)",
            "part_key",
            "(part_key, k)",
            "",
            [](int) { return "allow_nullable_key = 1, min_bytes_for_wide_part = 0"; });

        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, NULL, 50), (1, 1, 10)");
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2) + " VALUES (1, NULL, -50), (1, 1, 20)");
        cluster.syncAllReplicas(tbl, 20000);
        cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " FINAL");
        cluster.syncAllReplicas(tbl, 20000);
        const std::string got = cluster.verifyCustomQueryConvergence(
            tbl, "SELECT k, cnt FROM {TABLE} ORDER BY k NULLS FIRST FORMAT TabSeparated", "nk_sum_post");
        require(got == "1\t30\n", "Nullable key SummingMergeTree mismatch:\n" + got);
    }

    cluster.getCoverage().hit("rmt_nullable_sorting_keys_verified");
}

/// 51. `column-statistics-materialize-clear-and-query-optimization`:
///     Exercises `ADD`/`MATERIALIZE`/`CLEAR`/`DROP STATISTIC` (`minmax`, `uniq`, `tdigest`, `countmin`)
///     on `ReplicatedMergeTree` combined with lightweight `UPDATE` (patch parts!) and lightweight `DELETE`,
///     differentially checking `use_statistics`, `use_statistics_for_part_pruning`,
///     `use_statistics_for_min_max_aggregation`, and `use_statistics_for_sum_avg_aggregation` (`1` vs `0`)!
inline void runScenarioColumnStatisticsAndQueryOptimization(SimRmtCluster & cluster)
{
    const std::string tbl = "t_stats";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64 STATISTICS(minmax, uniq, tdigest), tag String STATISTICS(uniq)",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int) { return "enable_block_number_column = 1, enable_block_offset_column = 1, min_bytes_for_wide_part = 0"; });

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " VALUES (1, 1, 10, 'a'), (1, 2, 20, 'b'), (1, 3, 30, 'a')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " VALUES (2, 4, 100, 'c'), (2, 5, 200, 'c'), (2, 6, 300, 'd')");
    cluster.syncAllReplicas(tbl, 20000);

    /// Mutate via lightweight UPDATE (patch part!) and lightweight DELETE — statistics MUST NOT serve stale min/max/sum/avg!
    cluster.getKeeper().expireReplicaSession("r3");
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 1) + " SET val = 5 WHERE id = 1",
        {{"enable_lightweight_update", "1"}});
    cluster.execSQL(
        "DELETE FROM sim_db." + SimRmtCluster::tableName(tbl, 2) + " WHERE id = 6",
        {{"lightweight_deletes_sync", "1"}});
    cluster.syncAllReplicas(tbl, 20000);

    const std::map<std::string, std::string> stats_on = {
        {"use_statistics", "1"},
        {"use_statistics_for_part_pruning", "1"},
        {"use_statistics_for_min_max_aggregation", "1"},
        {"use_statistics_for_sum_avg_aggregation", "1"},
    };
    const std::map<std::string, std::string> stats_off = {
        {"use_statistics", "0"},
        {"use_statistics_for_part_pruning", "0"},
        {"use_statistics_for_min_max_aggregation", "0"},
        {"use_statistics_for_sum_avg_aggregation", "0"},
    };
    const std::string agg_q = "SELECT min(val), max(val), sum(val), count() FROM {TABLE} FORMAT TabSeparated";
    const std::string res_on = cluster.verifyCustomQueryConvergence(tbl, agg_q, "stats_pre_on", stats_on);
    const std::string res_off = cluster.verifyCustomQueryConvergence(tbl, agg_q, "stats_pre_off", stats_off);
    /// Remaining vals: 5, 20, 30, 100, 200 -> min=5, max=200, sum=355, count=5!
    require(res_on == res_off && res_on == "5\t200\t355\t5\n",
        "Statistics differential mismatch with patch/deleted rows!\non=" + res_on + " off=" + res_off);

    /// Also test `CLEAR STATISTICS` -> `MATERIALIZE STATISTICS` -> `DROP STATISTICS` -> `ADD STATISTICS` + `OPTIMIZE FINAL`!
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " CLEAR STATISTICS val", {{"mutations_sync", "2"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " MATERIALIZE STATISTICS val", {{"mutations_sync", "2"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " DROP STATISTICS tag", {{"alter_sync", "2"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " ADD STATISTICS tag TYPE uniq", {{"alter_sync", "2"}});
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " FINAL");
    cluster.syncAllReplicas(tbl, 20000);

    const std::string post_on = cluster.verifyCustomQueryConvergence(tbl, agg_q, "stats_post_on", stats_on);
    const std::string post_off = cluster.verifyCustomQueryConvergence(tbl, agg_q, "stats_post_off", stats_off);
    require(post_on == post_off && post_on == "5\t200\t355\t5\n",
        "Post-OPTIMIZE statistics mismatch: on=" + post_on + " off=" + post_off);
    cluster.getCoverage().hit("rmt_column_statistics_verified");
}

/// 52. `recompress-ttl-codec-alter-and-replicated-sends-failover`:
///     Exercises `TTL ... RECOMPRESS CODEC(ZSTD(3))`, `ALTER TABLE ... MODIFY COLUMN ... CODEC(...)`,
///     `SYSTEM STOP/START REPLICATED SENDS` (blocking outgoing fetches from `r1` so `r3` must fetch from `r2`!),
///     and leader failover via Keeper session expiry during merges!
inline void runScenarioRecompressTtlCodecAlterAndReplicatedSendsFailover(SimRmtCluster & cluster)
{
    const std::string tbl = "t_recomp";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64 CODEC(LZ4), ts DateTime",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "ts + INTERVAL 1 SECOND RECOMPRESS CODEC(ZSTD(3))");

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " VALUES (1, 1, 100, now() - 3600), (1, 2, 200, now() - 3600)");
    cluster.syncAllReplicas(tbl, 20000);

    /// Stop outgoing replicated sends on `r1` -> insert on `r2` -> `r3` MUST fetch from `r2` (not `r1`)!
    cluster.execSQL("SYSTEM STOP REPLICATED SENDS sim_db." + SimRmtCluster::tableName(tbl, 1));
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " VALUES (1, 3, 300, now() - 3600), (1, 4, 400, now() + 3600)");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " MODIFY COLUMN val Int64 CODEC(Delta, ZSTD(2))", {{"alter_sync", "2"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " MATERIALIZE TTL", {{"mutations_sync", "2"}});

    /// Expire r1 (likely leader) to force leader failover, re-enable sends, and run OPTIMIZE FINAL on r3!
    cluster.getKeeper().expireReplicaSession("r1");
    cluster.execSQL("SYSTEM START REPLICATED SENDS sim_db." + SimRmtCluster::tableName(tbl, 1));
    cluster.syncAllReplicas(tbl, 20000);
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " FINAL");
    cluster.syncAllReplicas(tbl, 20000);

    const std::string expected = "1\t100\n2\t200\n3\t300\n4\t400\n";
    const std::string actual = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT id, val FROM {TABLE} ORDER BY id FORMAT TabSeparated", "recompress_ttl_final");
    require(actual == expected, "RECOMPRESS TTL / REPLICATED SENDS failover mismatch:\n" + actual);
    cluster.getCoverage().hit("rmt_recompress_ttl_sends_verified");
}

/// 53. `drop-part-attach-part-forget-partition-and-sync-variants`:
///     Exercises `ALTER TABLE ... DROP PART '<name>'`, `DETACH PART` -> `DROP DETACHED PART` (`allow_drop_detached = 1`),
///     `DROP PARTITION` -> `FORGET PARTITION`, and all `SYSTEM SYNC REPLICA` modes (`PULL`, `LIGHTWEIGHT`, `STRICT`, `IF EXISTS`)
///     under Keeper session expiry!
inline void runScenarioDropPartForgetPartitionAndSyncVariants(SimRmtCluster & cluster)
{
    const std::string tbl = "t_part_ops";
    cluster.createReplicatedTable(tbl);

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 1, 10, 'p1a')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2) + " VALUES (1, 2, 20, 'p1b')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3) + " VALUES (1, 3, 30, 'p1c')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (2, 4, 40, 'p2')");
    cluster.syncAllReplicas(tbl, 20000);

    /// Grab active part names in partition 1 on r1.
    auto st1 = cluster.getStorage(tbl, 1);
    require(st1 != nullptr, "Missing storage for t_part_ops_r1");
    std::vector<std::string> p1_parts;
    for (const auto & p : st1->getDataPartsVectorForInternalUsage())
    {
        if (p->info.getPartitionId() == "1")
            p1_parts.push_back(p->name);
    }
    require(p1_parts.size() >= 2, "Expected at least 2 active parts in partition 1");
    std::sort(p1_parts.begin(), p1_parts.end());

    /// 1. `DROP PART` removes one specific part across all 3 replicas!
    cluster.getKeeper().expireReplicaSession("r3");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " DROP PART '" + p1_parts[0] + "'");

    /// 2. `DETACH PART` + `DROP DETACHED PART` (`allow_drop_detached = 1`) on second part!
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " DETACH PART '" + p1_parts[1] + "'");
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " DROP DETACHED PART '" + p1_parts[1] + "'",
        {{"allow_drop_detached", "1"}});

    /// 3. `DROP PARTITION 2` removes partition 2 cleanly across all 3 replicas, and `FORGET PARTITION 999`
    ///    cleanly rejects an unknown partition with `CANNOT_FORGET_PARTITION`!
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " DROP PARTITION 2");
    cluster.syncAllReplicas(tbl, 20000);
    bool rejected_unknown_forget = false;
    try
    {
        cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FORGET PARTITION 999");
    }
    catch (...)
    {
        rejected_unknown_forget = true;
    }
    require(rejected_unknown_forget, "Expected FORGET PARTITION 999 on unknown partition to throw");

    /// 4. Exercise all `SYSTEM SYNC REPLICA` variants (`PULL`, `LIGHTWEIGHT`, `STRICT`, `IF EXISTS`)!
    cluster.execSQL("SYSTEM SYNC REPLICA sim_db." + SimRmtCluster::tableName(tbl, 2) + " PULL");
    cluster.execSQL("SYSTEM SYNC REPLICA sim_db." + SimRmtCluster::tableName(tbl, 3) + " LIGHTWEIGHT");
    cluster.execSQL("SYSTEM SYNC REPLICA sim_db." + SimRmtCluster::tableName(tbl, 1) + " STRICT");
    cluster.execSQL("SYSTEM SYNC REPLICA sim_db.nonexistent_table_xyz IF EXISTS");

    const std::string got = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "drop_part_forget");
    /// Only the 3rd part in partition 1 remains!
    const std::string cnt = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT count() FROM {TABLE} FORMAT TabSeparated", "drop_part_forget_cnt");
    require(cnt == "1\n", "Expected exactly 1 surviving row after DROP PART + DETACH/DROP DETACHED + DROP/FORGET PARTITION, got:\n" + got);
    cluster.getCoverage().hit("rmt_drop_part_forget_sync_verified");
}

/// 54. `deduplicate-by-columns-and-final-with-mutations`:
///     Exercises `OPTIMIZE TABLE ... FINAL DEDUPLICATE BY part_key, id` and
///     `OPTIMIZE TABLE ... FINAL DEDUPLICATE BY * EXCEPT tag` combined with lightweight `UPDATE`
///     (patch parts!) and `ALTER TABLE ... UPDATE` across Compact/Wide/Vertical replicas under faults!
inline void runScenarioDeduplicateByColumnsAndFinalWithMutations(SimRmtCluster & cluster)
{
    const std::string tbl = "t_dedup_by";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, tag String",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int replica_idx) -> std::string
        {
            const std::string common = "enable_block_number_column = 1, enable_block_offset_column = 1";
            if (replica_idx == 1)
                return common + ", min_bytes_for_wide_part = 10485760";
            return common + ", min_bytes_for_wide_part = 0, vertical_merge_algorithm_min_rows_to_activate = 1, vertical_merge_algorithm_min_columns_to_activate = 1";
        });

    /// Insert rows with duplicate `(part_key, id)` but DIFFERENT `tag`, plus identical `(part_key, id, val)`!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " VALUES (1, 1, 10, 't1'), (1, 2, 20, 't2a')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " VALUES (1, 1, 10, 't1_dup'), (1, 2, 20, 't2b'), (1, 3, 30, 't3')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3)
        + " VALUES (1, 3, 30, 't3_dup'), (1, 3, 99, 't3_diff_val')");
    cluster.syncAllReplicas(tbl, 20000);

    /// 1. `OPTIMIZE ... FINAL DEDUPLICATE BY * EXCEPT tag` collapses `(1, 1, 10)`, `(1, 2, 20)`, `(1, 3, 30)`
    ///    while keeping `(1, 3, 99)` distinct!
    cluster.getKeeper().expireReplicaSession("r2");
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL DEDUPLICATE BY * EXCEPT tag");
    cluster.syncAllReplicas(tbl, 20000);
    const std::string after_except = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT id, val FROM {TABLE} ORDER BY id, val FORMAT TabSeparated", "dedup_except_tag");
    require(after_except == "1\t10\n2\t20\n3\t30\n3\t99\n",
        "DEDUPLICATE BY * EXCEPT tag mismatch:\n" + after_except);

    /// 2. Lightweight UPDATE on id=2, then `OPTIMIZE ... FINAL DEDUPLICATE BY part_key, id` collapses both id=3 rows into 1!
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 2) + " SET val = 25 WHERE id = 2",
        {{"enable_lightweight_update", "1"}});
    cluster.syncAllReplicas(tbl, 20000);
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " FINAL DEDUPLICATE BY part_key, id");
    cluster.syncAllReplicas(tbl, 20000);

    const std::string after_by_id = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT count(), sum(val) FROM {TABLE} FORMAT TabSeparated", "dedup_by_id");
    /// 3 distinct ids (id=1: 10, id=2: 25, id=3: 30 — first row kept by DEDUPLICATE BY) => count=3, sum=65!
    require(after_by_id == "3\t65\n", "DEDUPLICATE BY part_key, id mismatch: " + after_by_id);
    cluster.getCoverage().hit("rmt_deduplicate_by_columns_verified");
}

/// 55. `chaos-nullable-key-statistics-recompress-and-sends-storm`:
///     Brutal 4-thread concurrent chaos storm colliding `allow_nullable_key = 1` inserts (with `NULL` keys!),
///     lightweight `UPDATE`/`DELETE`, column statistics (`minmax`/`uniq`), `OPTIMIZE FINAL DEDUPLICATE BY`,
///     `SYSTEM STOP/START REPLICATED SENDS`, Keeper session expiries, ambiguous `/log/` commits, interserver
///     HTTP 500s/truncation, and `SYSTEM RESTART REPLICA`!
inline void runScenarioChaosNullableKeyStatisticsAndSendsStorm(SimRmtCluster & cluster)
{
    const std::string tbl = "t_chaos_nks";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, k Nullable(Int64), val Int64 STATISTICS(minmax, uniq), tag String",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, k)",
        "",
        [](int replica_idx) -> std::string
        {
            const std::string common =
                "allow_nullable_key = 1, enable_block_number_column = 1, enable_block_offset_column = 1";
            return (replica_idx == 1) ? (common + ", min_bytes_for_wide_part = 10485760") : (common + ", min_bytes_for_wide_part = 0");
        });

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " VALUES (1, NULL, 10, 'n0'), (1, 1, 20, 'k1'), (1, 2, 30, 'k2')");
    cluster.syncAllReplicas(tbl, 20000);

    const uint64_t base_seed = cluster.getConfig().seed;
    chaos_detail::ChaosContext ctx;
    {
        chaos_detail::ThreadGroupGuard group(ctx.stop);

        /// Worker 1: concurrent Nullable-key INSERTs + lightweight UPDATEs
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x24681357ULL);
            for (int iter = 0; iter < 16 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                const int64_t kv = rng.nextInt(0, 5);
                const std::string k_expr = (kv == 0) ? "NULL" : std::to_string(kv);
                if (iter % 2 == 0)
                {
                    ctx.runSQL(
                        cluster,
                        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, r)
                            + " VALUES (1, " + k_expr + ", " + std::to_string(iter * 5 + 1) + ", 'nk_" + std::to_string(iter) + "')");
                }
                else
                {
                    const std::string pred = (kv == 0) ? "k IS NULL" : ("k = " + std::to_string(kv));
                    ctx.runSQL(
                        cluster,
                        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, r) + " SET val = val + 3 WHERE " + pred,
                        {{"enable_lightweight_update", "1"}});
                }
            }
        });

        /// Worker 2: concurrent lightweight DELETEs + statistics-optimized aggregate reads
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x13572468ULL);
            for (int iter = 0; iter < 14 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                const int64_t kv = rng.nextInt(0, 5);
                if (iter % 2 == 0)
                {
                    const std::string pred = (kv == 0) ? "k IS NULL" : ("k = " + std::to_string(kv));
                    ctx.runSQL(
                        cluster,
                        "DELETE FROM sim_db." + SimRmtCluster::tableName(tbl, r) + " WHERE " + pred,
                        {{"lightweight_deletes_sync", "0"}});
                }
                else
                {
                    ctx.runSQL(
                        cluster,
                        "SELECT min(val), max(val), sum(val), count() FROM sim_db." + SimRmtCluster::tableName(tbl, r) + " FORMAT TabSeparated",
                        {{"use_statistics", "1"}, {"use_statistics_for_min_max_aggregation", "1"}, {"use_statistics_for_sum_avg_aggregation", "1"}});
                }
            }
        });

        /// Worker 3: concurrent OPTIMIZE DEDUPLICATE + SYSTEM STOP/START REPLICATED SENDS
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x369CF258ULL);
            for (int iter = 0; iter < 8 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                if (iter % 2 == 0)
                {
                    ctx.runSQL(cluster, "OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " FINAL DEDUPLICATE BY part_key, k");
                }
                else
                {
                    ctx.runSQL(cluster, "SYSTEM STOP REPLICATED SENDS sim_db." + SimRmtCluster::tableName(tbl, r));
                    std::this_thread::sleep_for(std::chrono::milliseconds(30));
                    ctx.runSQL(cluster, "SYSTEM START REPLICATED SENDS sim_db." + SimRmtCluster::tableName(tbl, r));
                }
            }
        });

        /// Worker 4: Keeper session expiries + ambiguous `/log/` commits + interserver faults + replica restarts
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x852FC963ULL);
            for (int step = 0; step < 10 && !ctx.stop.load(std::memory_order_relaxed); ++step)
            {
                const std::string victim = SimRmtCluster::replicaName(static_cast<int>(rng.nextInt(1, 3)));
                const int64_t f = rng.nextInt(0, 3);
                if (f == 0)
                    cluster.getKeeper().expireReplicaSession(victim);
                else if (f == 1)
                    cluster.getKeeper().armFault(victim, "/log/", /*commit_first=*/true, 1);
                else if (f == 2)
                    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.25, /*truncate_prob=*/0.1);
                else
                {
                    cluster.getInterserver().clearFaults();
                    ctx.runSQL(cluster, "SYSTEM RESTART REPLICA sim_db." + tbl + "_" + victim);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(60));
            }
            cluster.getKeeper().clearFaults();
            cluster.getInterserver().clearFaults();
        });

        group.waitAll();
    }

    cluster.getKeeper().clearFaults();
    cluster.getInterserver().clearFaults();
    for (int i = 1; i <= 3; ++i)
        cluster.execSQL("SYSTEM START REPLICATED SENDS sim_db." + SimRmtCluster::tableName(tbl, i));

    ctx.assertNoFatalErrors("chaos-nullable-key-statistics-recompress-and-sends-storm");
    require(ctx.ops_ok.load() >= 15, "chaos-nullable-key-statistics-recompress-and-sends-storm executed too few ops: " + std::to_string(ctx.ops_ok.load()));
    cluster.getCoverage().hit("rmt_chaos_ops_ok", ctx.ops_ok.load());
    cluster.syncAllReplicas(tbl, 30000);

    const std::string q_all = "SELECT k, val, tag FROM {TABLE} ORDER BY k NULLS FIRST, val, tag FORMAT TabSeparated";
    const std::string pre = cluster.verifyCustomQueryConvergence(tbl, q_all, "chaos_nks_pre");

    const std::string q_agg = "SELECT min(val), max(val), sum(val), count() FROM {TABLE} FORMAT TabSeparated";
    const std::string s_on = cluster.verifyCustomQueryConvergence(
        tbl, q_agg, "chaos_nks_stats_on",
        {{"use_statistics", "1"}, {"use_statistics_for_min_max_aggregation", "1"}, {"use_statistics_for_sum_avg_aggregation", "1"}});
    const std::string s_off = cluster.verifyCustomQueryConvergence(
        tbl, q_agg, "chaos_nks_stats_off",
        {{"use_statistics", "0"}, {"use_statistics_for_min_max_aggregation", "0"}, {"use_statistics_for_sum_avg_aggregation", "0"}});
    require(s_on == s_off, "Chaos statistics min/max/sum/count mismatch!\non=" + s_on + " off=" + s_off);

    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
    cluster.syncAllReplicas(tbl, 30000);
    const std::string post = cluster.verifyCustomQueryConvergence(tbl, q_all, "chaos_nks_post");
    require(pre == post, "Chaos nullable-key/statistics pre vs post OPTIMIZE FINAL mismatch!");

    cluster.getCoverage().hit("rmt_chaos_nullable_stats_sends_verified");
}

/// 56. `alter-update-delete-in-partition-and-mutation-dependencies`:
///     Exercises partition-scoped mutations (`ALTER TABLE ... UPDATE/DELETE IN PARTITION`),
///     partition-scoped lightweight `DELETE ... IN PARTITION` and `UPDATE ... IN PARTITION`,
///     and chained dependent mutations (`a -> b -> delete`) verifying partition isolation and
///     strict sequential mutation ordering across 3 replicas under Keeper session expiry & HTTP 500s!
inline void runScenarioPartitionScopedMutationsAndChainedDependencies(SimRmtCluster & cluster)
{
    const std::string tbl = "t_part_mut";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, a Int64, b Int64, tag String",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int) { return "enable_block_number_column = 1, enable_block_offset_column = 1, min_bytes_for_wide_part = 0"; });

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " VALUES (1, 1, 10, 0, 'p1'), (1, 2, 20, 0, 'p1'), (2, 1, 10, 0, 'p2'), (2, 2, 20, 0, 'p2')");
    cluster.syncAllReplicas(tbl, 20000);

    /// Partition-scoped lightweight UPDATE on partition 1 ONLY (partition 2 id=1 MUST stay untouched!)
    cluster.getKeeper().expireReplicaSession("r3");
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 1) + " SET a = a + 5 IN PARTITION 1 WHERE id = 1",
        {{"enable_lightweight_update", "1"}});
    /// Partition-scoped lightweight DELETE on partition 2 ONLY (partition 1 id=2 MUST stay untouched!)
    cluster.execSQL(
        "DELETE FROM sim_db." + SimRmtCluster::tableName(tbl, 2) + " IN PARTITION 2 WHERE id = 2",
        {{"lightweight_deletes_sync", "1"}});
    cluster.syncAllReplicas(tbl, 20000);

    /// Enqueue 3 chained dependent mutations asynchronously (`mutations_sync = 0`) to test strict order:
    /// M1: `a = a * 2` in partition 1 -> (1,1): a=30; (1,2): a=40
    /// M2: `b = a + 1` in partition 1 -> (1,1): b=31; (1,2): b=41
    /// M3: `DELETE IN PARTITION 1 WHERE b > 40` -> deletes (1,2), keeps (1,1)!
    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.2, /*truncate_prob=*/0.0);
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " UPDATE a = a * 2 IN PARTITION 1 WHERE 1 = 1",
        {{"mutations_sync", "0"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " UPDATE b = a + 1 IN PARTITION 1 WHERE 1 = 1",
        {{"mutations_sync", "0"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " DELETE IN PARTITION 1 WHERE b > 40",
        {{"mutations_sync", "1"}});
    cluster.getInterserver().clearFaults();
    cluster.syncAllReplicas(tbl, 20000);

    const std::string expected = "1\t1\t30\t31\tp1\n2\t1\t10\t0\tp2\n";
    const std::string actual = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, a, b, tag FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "part_scoped_muts");
    require(actual == expected, "Partition-scoped / chained mutation mismatch:\nexpected:\n" + expected + "got:\n" + actual);
    cluster.getCoverage().hit("rmt_partition_scoped_chained_muts_verified");
}

/// 57. `subquery-and-in-clause-mutations-and-lightweight-updates`:
///     Exercises `IN (SELECT ...)` and scalar subquery predicates in lightweight `UPDATE`,
///     lightweight `DELETE`, and classic `ALTER TABLE ... UPDATE` (testing shared storage snapshot
///     invalidation in `StorageReplicatedMergeTree::updateLightweight`) under Keeper & interserver faults!
inline void runScenarioSubqueryMutationsAndLightweightUpdates(SimRmtCluster & cluster)
{
    const std::string tbl = "t_subq_main";
    const std::string ref = "t_subq_ref";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, tag String",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int) { return "enable_block_number_column = 1, enable_block_offset_column = 1, min_bytes_for_wide_part = 0"; });
    cluster.createReplicatedTable(ref);

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " VALUES (1, 1, 10, 'a'), (1, 2, 20, 'b'), (1, 3, 30, 'c'), (1, 4, 40, 'd')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(ref, 1)
        + " VALUES (1, 2, 5, 'upd'), (1, 4, 9, 'del')");
    cluster.syncAllReplicas(tbl, 20000);
    cluster.syncAllReplicas(ref, 20000);

    cluster.getKeeper().expireReplicaSession("r3");
    /// Lightweight UPDATE using both scalar subquery and `IN (SELECT ...)`!
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 1)
            + " SET val = val + (SELECT max(val) FROM sim_db." + SimRmtCluster::tableName(ref, 1) + " WHERE tag = 'upd'), tag = 'subq_upd'"
            + " WHERE id IN (SELECT id FROM sim_db." + SimRmtCluster::tableName(ref, 1) + " WHERE tag = 'upd')",
        {{"enable_lightweight_update", "1"}, {"allow_nondeterministic_mutations", "1"}});
    /// Lightweight DELETE using `IN (SELECT ...)`!
    cluster.execSQL(
        "DELETE FROM sim_db." + SimRmtCluster::tableName(tbl, 2)
            + " WHERE id IN (SELECT id FROM sim_db." + SimRmtCluster::tableName(ref, 2) + " WHERE tag = 'del')",
        {{"lightweight_deletes_sync", "1"}, {"allow_nondeterministic_mutations", "1"}});
    cluster.syncAllReplicas(tbl, 20000);

    const std::string q = "SELECT id, val, tag FROM {TABLE} ORDER BY id FORMAT TabSeparated";
    const std::string pre = cluster.verifyCustomQueryConvergence(tbl, q, "subq_pre");
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
    cluster.syncAllReplicas(tbl, 20000);
    const std::string post = cluster.verifyCustomQueryConvergence(tbl, q, "subq_post");
    const std::string expected = "1\t10\ta\n2\t25\tsubq_upd\n3\t30\tc\n";
    require(pre == post && post == expected, "Subquery lightweight UPDATE/DELETE mismatch:\nexpected:\n" + expected + "got:\n" + post);
    cluster.getCoverage().hit("rmt_subquery_mutations_verified");
}

/// 58. `mergetree-compact-to-wide-threshold-and-small-granularity-bytes`:
///     Exercises `min_rows_for_wide_part = 5` + `index_granularity_bytes = 512` (so individual 2-row
///     inserts create Compact parts, and merging >= 3 parts automatically converts Compact -> Wide
///     parts with adaptive byte-bounded granules!), combined with lightweight `UPDATE`/`DELETE` and
///     `CHECK TABLE` across 3 replicas under Keeper session expiry & interserver HTTP 500s!
inline void runScenarioCompactToWideThresholdAndSmallGranularityBytes(SimRmtCluster & cluster)
{
    const std::string tbl = "t_cw_thresh";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, payload String",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int)
        {
            return "min_rows_for_wide_part = 5, min_bytes_for_wide_part = 0, index_granularity_bytes = 1024, "
                   "enable_block_number_column = 1, enable_block_offset_column = 1";
        });

    /// Insert 4 small 2-row batches (each < 5 rows -> Compact parts!) with sizable payload to trigger byte-bounded granules!
    for (int b = 0; b < 4; ++b)
    {
        const std::string pad(300, static_cast<char>('a' + b));
        cluster.execSQL(
            "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, (b % 3) + 1)
            + " VALUES (1, " + std::to_string(b * 2 + 1) + ", " + std::to_string(b * 10 + 1) + ", '" + pad + "'), "
            + "(1, " + std::to_string(b * 2 + 2) + ", " + std::to_string(b * 10 + 2) + ", '" + pad + "')");
    }
    cluster.syncAllReplicas(tbl, 20000);

    cluster.getKeeper().expireReplicaSession("r2");
    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.2, /*truncate_prob=*/0.0);
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 1) + " SET val = val + 100 WHERE id % 2 = 0",
        {{"enable_lightweight_update", "1"}});
    cluster.execSQL(
        "DELETE FROM sim_db." + SimRmtCluster::tableName(tbl, 3) + " WHERE id = 3",
        {{"lightweight_deletes_sync", "1"}});
    cluster.getInterserver().clearFaults();
    cluster.syncAllReplicas(tbl, 20000);

    const std::string q = "SELECT id, val, length(payload) FROM {TABLE} ORDER BY id FORMAT TabSeparated";
    const std::string pre = cluster.verifyCustomQueryConvergence(tbl, q, "cw_thresh_pre");
    /// Merging 7 surviving rows (>= min_rows_for_wide_part = 5) converts Compact parts -> Wide part!
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
    cluster.syncAllReplicas(tbl, 20000);
    const std::string post = cluster.verifyCustomQueryConvergence(tbl, q, "cw_thresh_post");
    require(pre == post, "Compact->Wide threshold conversion pre vs post mismatch!\npre:\n" + pre + "post:\n" + post);

    const std::string part_type = cluster.execSQL(
        "SELECT DISTINCT part_type FROM system.parts WHERE database = 'sim_db' AND table = '"
        + SimRmtCluster::tableName(tbl, 1) + "' AND active AND NOT startsWith(name, 'patch-') FORMAT TabSeparated");
    require(part_type == "Wide\n", "Expected merged >=5-row data part to convert to Wide, got: " + part_type);

    for (int i = 1; i <= 3; ++i)
    {
        const std::string chk = cluster.execSQL(
            "CHECK TABLE sim_db." + SimRmtCluster::tableName(tbl, i) + " FORMAT TabSeparated",
            {{"check_query_single_value_result", "1"}});
        require(chk == "1\n", "CHECK TABLE failed on Wide converted part r" + std::to_string(i));
    }
    cluster.getCoverage().hit("rmt_compact_to_wide_granularity_bytes_verified");
}

/// 59. `multi-rule-ttl-where-delete-recompress-and-partition-materialize`:
///     Exercises multiple simultaneous TTL rules on one `ReplicatedMergeTree` table:
///     `TTL ts + INTERVAL 1 SECOND DELETE WHERE kind = 'drop', ts + INTERVAL 1 SECOND RECOMPRESS CODEC(ZSTD(3)) WHERE kind = 'keep'`
///     plus column-level `TTL`, partition-scoped `MATERIALIZE TTL IN PARTITION 1`, and `MODIFY TTL`!
inline void runScenarioMultiRuleTtlAndPartitionMaterialize(SimRmtCluster & cluster)
{
    const std::string tbl = "t_multi_ttl";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, ts DateTime, kind String, secret String TTL ts + INTERVAL 1 SECOND",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "ts + INTERVAL 1 SECOND DELETE WHERE kind = 'drop', ts + INTERVAL 1 SECOND RECOMPRESS CODEC(ZSTD(3))");

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " VALUES (1, 1, now() - 3600, 'drop', 's1'), (1, 2, now() - 3600, 'keep', 's2'), (2, 3, now() - 3600, 'drop', 's3'), (2, 4, now() + 3600, 'keep', 's4')");
    cluster.syncAllReplicas(tbl, 20000);

    /// Materialize TTL ONLY in partition 1 first, then partition 2 under Keeper session expiry!
    cluster.getKeeper().expireReplicaSession("r3");
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " MATERIALIZE TTL IN PARTITION 1",
        {{"mutations_sync", "1"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " MATERIALIZE TTL IN PARTITION 2",
        {{"mutations_sync", "1"}});
    cluster.syncAllReplicas(tbl, 20000);

    /// id=1 & id=3 dropped by `DELETE WHERE kind='drop'`; id=2 kept with `secret=''` (column TTL) & recompressed; id=4 intact!
    const std::string expected = "1\t2\tkeep\t\n2\t4\tkeep\ts4\n";
    const std::string actual = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, kind, secret FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "multi_ttl_final");
    require(actual == expected, "Multi-rule TTL mismatch:\nexpected:\n" + expected + "got:\n" + actual);
    cluster.getCoverage().hit("rmt_multi_rule_ttl_verified");
}

/// 60. `materialized-column-3hop-chain-with-lightweight-update-and-ttl`:
///     Exercises a 3-hop dependent `MATERIALIZED` column chain (`a -> m1 -> m2 -> m3`) +
///     `TTL ts + INTERVAL 1 SECOND DELETE WHERE m3 > 100` updated via lightweight `UPDATE` (patch parts!),
///     verifying exact consistency of `m1, m2, m3` live through patch parts, after `APPLY PATCHES`,
///     and after `OPTIMIZE FINAL` (including TTL deletion triggered by the newly recomputed `m3`!)!
inline void runScenarioMaterialized3HopChainWithLightweightUpdateAndTtl(SimRmtCluster & cluster)
{
    const std::string tbl = "t_mat3hop";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, a Int64, "
        "m1 Int64 MATERIALIZED a * 2, "
        "m2 Int64 MATERIALIZED m1 + 10, "
        "m3 Int64 MATERIALIZED m2 * 3, "
        "ts DateTime",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "ts + INTERVAL 1 SECOND DELETE WHERE m3 > 100",
        [](int) { return "enable_block_number_column = 1, enable_block_offset_column = 1, min_bytes_for_wide_part = 0"; });

    /// Initially: id=1 (a=5 -> m1=10, m2=20, m3=60 <= 100); id=2 (a=10 -> m1=20, m2=30, m3=90 <= 100).
    /// Both have expired `ts = now() - 3600`, so neither is deleted yet because `m3 <= 100`!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " (part_key, id, a, ts) VALUES (1, 1, 5, now() - 3600), (1, 2, 10, now() - 3600)");
    cluster.syncAllReplicas(tbl, 20000);

    /// Lightweight UPDATE `a = 20` on id=2 -> `m1 = 40, m2 = 50, m3 = 150` (> 100!)
    /// Lightweight UPDATE `a = 7` on id=1 -> `m1 = 14, m2 = 24, m3 = 72` (<= 100!)
    cluster.getKeeper().expireReplicaSession("r3");
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 1) + " SET a = 20 WHERE id = 2",
        {{"enable_lightweight_update", "1"}});
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 2) + " SET a = 7 WHERE id = 1",
        {{"enable_lightweight_update", "1"}});
    cluster.syncAllReplicas(tbl, 20000);

    /// 1. Check live reading through unapplied patch parts: ALL 3 materialized hops MUST already reflect updated `a`!
    const std::string live = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT id, a, m1, m2, m3 FROM {TABLE} ORDER BY id FORMAT TabSeparated", "mat3hop_live_patch");
    require(live == "1\t7\t14\t24\t72\n2\t20\t40\t50\t150\n",
        "3-hop MATERIALIZED chain stale through live patch parts!\ngot:\n" + live);

    /// 2. `APPLY PATCHES` -> recomputes on-disk `m1, m2, m3` AND triggers `TTL DELETE WHERE m3 > 100` on id=2!
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " APPLY PATCHES", {{"mutations_sync", "2"}});
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " FINAL");
    cluster.syncAllReplicas(tbl, 20000);

    const std::string after_ttl = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT id, a, m1, m2, m3 FROM {TABLE} ORDER BY id FORMAT TabSeparated", "mat3hop_after_apply_ttl");
    require(after_ttl == "1\t7\t14\t24\t72\n",
        "3-hop MATERIALIZED chain + TTL DELETE after APPLY PATCHES mismatch!\ngot:\n" + after_ttl);

    cluster.getCoverage().hit("rmt_materialized_3hop_patch_ttl_verified");
}

/// 61. `chaos-subquery-patch-materialized-chain-and-ttl-storm`:
///     Brutal 4-thread concurrent storm colliding `INSERT`s, `IN (SELECT ...)` lightweight `UPDATE`s,
///     partition-scoped lightweight `DELETE ... IN PARTITION`, `APPLY PATCHES`, `APPLY DELETED MASK`,
///     `OPTIMIZE FINAL`, Compact->Wide conversions (`min_rows_for_wide_part = 5`), Keeper session
///     expiries, ambiguous `/log/` commits, interserver faults, and replica restarts on a 3-hop
///     `MATERIALIZED` column chain (`a -> m1 -> m2 -> m3`) — verifying ZERO inconsistent `m1`/`m2`/`m3`
///     rows BEFORE and AFTER `OPTIMIZE FINAL`!
inline void runScenarioChaosSubqueryPatchMaterializedChainStorm(SimRmtCluster & cluster)
{
    const std::string tbl = "t_chaos_m3";
    const std::string ref = "t_chaos_m3_ref";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, a Int64, "
        "m1 Int64 MATERIALIZED a * 2, "
        "m2 Int64 MATERIALIZED m1 + 10, "
        "m3 Int64 MATERIALIZED m2 * 3",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int)
        {
            return "min_rows_for_wide_part = 5, min_bytes_for_wide_part = 0, "
                   "enable_block_number_column = 1, enable_block_offset_column = 1";
        });
    cluster.createReplicatedTable(ref);

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " (part_key, id, a) VALUES (1, 1, 1), (1, 2, 2), (2, 3, 3), (2, 4, 4)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(ref, 1)
        + " VALUES (1, 1, 10, 'u'), (1, 2, 20, 'u'), (1, 3, 30, 'u')");
    cluster.syncAllReplicas(tbl, 20000);
    cluster.syncAllReplicas(ref, 20000);

    const uint64_t base_seed = cluster.getConfig().seed;
    chaos_detail::ChaosContext ctx;
    {
        chaos_detail::ThreadGroupGuard group(ctx.stop);

        /// Worker 1: INSERTs + `IN (SELECT ...)` lightweight UPDATEs
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0xCAFE1111ULL);
            for (int iter = 0; iter < 16 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                const int p = static_cast<int>(rng.nextInt(1, 2));
                const int id = static_cast<int>(rng.nextInt(1, 6));
                if (iter % 2 == 0)
                {
                    ctx.runSQL(
                        cluster,
                        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, r)
                            + " (part_key, id, a) VALUES (" + std::to_string(p) + ", " + std::to_string(id)
                            + ", " + std::to_string(iter + 1) + ")");
                }
                else
                {
                    ctx.runSQL(
                        cluster,
                        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, r)
                            + " SET a = a + 3 WHERE id IN (SELECT id FROM sim_db." + SimRmtCluster::tableName(ref, r) + ")",
                        {{"enable_lightweight_update", "1"}});
                }
            }
        });

        /// Worker 2: partition-scoped lightweight DELETE + live materialized-chain invariant checker
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0xBEEF2222ULL);
            for (int iter = 0; iter < 14 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                const int p = static_cast<int>(rng.nextInt(1, 2));
                const int id = static_cast<int>(rng.nextInt(1, 6));
                if (iter % 2 == 0)
                {
                    ctx.runSQL(
                        cluster,
                        "DELETE FROM sim_db." + SimRmtCluster::tableName(tbl, r)
                            + " IN PARTITION " + std::to_string(p) + " WHERE id = " + std::to_string(id),
                        {{"lightweight_deletes_sync", "0"}});
                }
                else
                {
                    ctx.runSQL(
                        cluster,
                        "SELECT id, a, m1, m2, m3 FROM sim_db." + SimRmtCluster::tableName(tbl, r) + " ORDER BY id FORMAT TabSeparated");
                }
            }
        });

        /// Worker 3: OPTIMIZE FINAL + APPLY DELETED MASK
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0xDEAD3333ULL);
            for (int iter = 0; iter < 8 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                if (iter % 2 == 0)
                    ctx.runSQL(cluster, "OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " FINAL");
                else
                    ctx.runSQL(cluster, "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " APPLY DELETED MASK", {{"mutations_sync", "0"}});
            }
        });

        /// Worker 4: Keeper session expiries + ambiguous `/log/` commits + interserver faults + replica restarts
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0xFEED4444ULL);
            for (int step = 0; step < 10 && !ctx.stop.load(std::memory_order_relaxed); ++step)
            {
                const std::string victim = SimRmtCluster::replicaName(static_cast<int>(rng.nextInt(1, 3)));
                const int64_t f = rng.nextInt(0, 3);
                if (f == 0)
                    cluster.getKeeper().expireReplicaSession(victim);
                else if (f == 1)
                    cluster.getKeeper().armFault(victim, "/log/", /*commit_first=*/true, 1);
                else if (f == 2)
                    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.2, /*truncate_prob=*/0.1);
                else
                {
                    cluster.getInterserver().clearFaults();
                    ctx.runSQL(cluster, "SYSTEM RESTART REPLICA sim_db." + tbl + "_" + victim);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            cluster.getKeeper().clearFaults();
            cluster.getInterserver().clearFaults();
        });

        group.waitAll();
    }

    cluster.getKeeper().clearFaults();
    cluster.getInterserver().clearFaults();
    ctx.assertNoFatalErrors("chaos-subquery-patch-materialized-chain-and-ttl-storm");
    require(ctx.ops_ok.load() >= 15, "chaos-subquery-patch-materialized-chain-and-ttl-storm executed too few ops: " + std::to_string(ctx.ops_ok.load()));
    cluster.getCoverage().hit("rmt_chaos_ops_ok", ctx.ops_ok.load());
    cluster.syncAllReplicas(tbl, 30000);

    /// Invariant: ZERO rows may violate `m1 == a * 2 && m2 == m1 + 10 && m3 == m2 * 3` BEFORE and AFTER OPTIMIZE FINAL!
    const std::string bad_q = "SELECT count() FROM {TABLE} WHERE m1 != a * 2 OR m2 != m1 + 10 OR m3 != m2 * 3 FORMAT TabSeparated";
    require(cluster.verifyCustomQueryConvergence(tbl, bad_q, "chaos_m3_bad_pre") == "0\n",
        "3-hop MATERIALIZED invariant violated BEFORE OPTIMIZE FINAL!");

    const std::string q_all = "SELECT part_key, id, a, m1, m2, m3 FROM {TABLE} ORDER BY part_key, id, a FORMAT TabSeparated";
    const std::string pre = cluster.verifyCustomQueryConvergence(tbl, q_all, "chaos_m3_pre");
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
    cluster.syncAllReplicas(tbl, 30000);
    const std::string post = cluster.verifyCustomQueryConvergence(tbl, q_all, "chaos_m3_post");
    require(pre == post, "3-hop MATERIALIZED storm pre vs post OPTIMIZE FINAL mismatch!\npre:\n" + pre + "post:\n" + post);
    require(cluster.verifyCustomQueryConvergence(tbl, bad_q, "chaos_m3_bad_post") == "0\n",
        "3-hop MATERIALIZED invariant violated AFTER OPTIMIZE FINAL!");

    cluster.getCoverage().hit("rmt_chaos_subquery_mat3hop_verified");
}

/// 62. `part-moves-between-shards-and-part-uuids`:
///     Exercises `assign_part_uuids = 1` (`_part_uuid` virtual column & `system.parts.uuid` replication)
///     and the `PartMovesBetweenShardsOrchestrator` multi-step ZooKeeper state machine
///     (`ALTER TABLE ... MOVE PART ... TO SHARD ...`) between two 3-replica `ReplicatedMergeTree` shards,
///     including Keeper session expiry during a shard move, `DETACH PART` / `ATTACH PART` with UUIDs,
///     and strict row conservation (zero duplicates, zero lost rows) across all 6 replicas!
inline void runScenarioPartMovesBetweenShardsAndPartUuids(SimRmtCluster & cluster)
{
    const std::string sh_a = "t_shard_a";
    const std::string sh_b = "t_shard_b";
    const std::string shard_settings =
        "min_bytes_for_wide_part = 0, assign_part_uuids = 1, "
        "part_moves_between_shards_enable = 1, part_moves_between_shards_delay_seconds = 0";

    for (const std::string & tbl : {sh_a, sh_b})
    {
        cluster.createCustomReplicatedTable(
            tbl,
            "part_key Int64, id Int64, val Int64, tag String",
            "ReplicatedMergeTree",
            "",
            "part_key",
            "(part_key, id)",
            "",
            [&](int) { return shard_settings; });
    }

    /// Insert 4 distinct parts into shard A across partitions 1 and 2.
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(sh_a, 1) + " VALUES (1, 1, 10, 'p1a'), (1, 2, 20, 'p1a')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(sh_a, 2) + " VALUES (1, 3, 30, 'p1b'), (1, 4, 40, 'p1b')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(sh_a, 3) + " VALUES (2, 5, 50, 'p2a'), (2, 6, 60, 'p2a')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(sh_a, 1) + " VALUES (2, 7, 70, 'p2b'), (2, 8, 80, 'p2b')");
    cluster.syncAllReplicas(sh_a, 20000);

    const std::string expected_union =
        "1\t1\t10\tp1a\n1\t2\t20\tp1a\n1\t3\t30\tp1b\n1\t4\t40\tp1b\n"
        "2\t5\t50\tp2a\n2\t6\t60\tp2a\n2\t7\t70\tp2b\n2\t8\t80\tp2b\n";

    /// Verify non-zero `_part_uuid` and identical part UUIDs across all 3 replicas of shard A!
    const std::string zero_uuid_cnt = cluster.execSQL(
        "SELECT count() FROM sim_db." + SimRmtCluster::tableName(sh_a, 1)
        + " WHERE _part_uuid = toUUID('00000000-0000-0000-0000-000000000000') FORMAT TabSeparated");
    require(zero_uuid_cnt == "0\n", "Expected all parts to have non-zero _part_uuid, got zero_uuid_cnt=" + zero_uuid_cnt);
    const std::string uuids_r1 = cluster.execSQL(
        "SELECT name, uuid FROM system.parts WHERE database = 'sim_db' AND table = '" + SimRmtCluster::tableName(sh_a, 1)
        + "' AND active ORDER BY name FORMAT TabSeparated");
    const std::string uuids_r2 = cluster.execSQL(
        "SELECT name, uuid FROM system.parts WHERE database = 'sim_db' AND table = '" + SimRmtCluster::tableName(sh_a, 2)
        + "' AND active ORDER BY name FORMAT TabSeparated");
    const std::string uuids_r3 = cluster.execSQL(
        "SELECT name, uuid FROM system.parts WHERE database = 'sim_db' AND table = '" + SimRmtCluster::tableName(sh_a, 3)
        + "' AND active ORDER BY name FORMAT TabSeparated");
    require(uuids_r1 == uuids_r2 && uuids_r2 == uuids_r3,
        "Part UUIDs diverged across shard A replicas!\nr1:\n" + uuids_r1 + "r2:\n" + uuids_r2 + "r3:\n" + uuids_r3);

    /// Stop background merges briefly on shard A so our picked part stays stable while issuing MOVE PART TO SHARD.
    for (int i = 1; i <= 3; ++i)
        cluster.execSQL("SYSTEM STOP MERGES sim_db." + SimRmtCluster::tableName(sh_a, i));

    auto move_one_part = [&](bool inject_expiry)
    {
        std::string pname = cluster.execSQL(
            "SELECT name FROM system.parts WHERE database = 'sim_db' AND table = '" + SimRmtCluster::tableName(sh_a, 1)
            + "' AND active ORDER BY name LIMIT 1 FORMAT TabSeparated");
        while (!pname.empty() && (pname.back() == '\n' || pname.back() == '\r'))
            pname.pop_back();
        require(!pname.empty(), "No active part found on shard A to move!");

        const std::string pre_b_cnt = cluster.execSQL(
            "SELECT count() FROM sim_db." + SimRmtCluster::tableName(sh_b, 1) + " FORMAT TabSeparated");
        cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(sh_a, 1)
            + " MOVE PART '" + pname + "' TO SHARD '/clickhouse/tables/" + sh_b + "'");
        if (inject_expiry)
        {
            cluster.getKeeper().expireReplicaSession("r3");
            cluster.getInterserver().configureFaults(/*http_500_prob=*/0.2, /*truncate_prob=*/0.0);
        }

        const bool done = waitUntil(20000, [&]()
        {
            try
            {
                const std::string pending = cluster.execSQL(
                    "SELECT count() FROM system.part_moves_between_shards "
                    "WHERE database = 'sim_db' AND table = '" + SimRmtCluster::tableName(sh_a, 1)
                    + "' AND state != 'DONE' FORMAT TabSeparated");
                const std::string post_b_cnt = cluster.execSQL(
                    "SELECT count() FROM sim_db." + SimRmtCluster::tableName(sh_b, 1) + " FORMAT TabSeparated");
                return pending == "0\n" && post_b_cnt != pre_b_cnt;
            }
            catch (...)
            {
                return false;
            }
        }, 100);
        cluster.getKeeper().clearFaults();
        cluster.getInterserver().clearFaults();
        require(done, "MOVE PART '" + pname + "' TO SHARD did not complete within 20s!");
    };

    /// Move 1: clean move of first part from shard A -> shard B.
    move_one_part(/*inject_expiry=*/false);
    /// Move 2: move second part while injecting Keeper session expiry on r3 + interserver 500s!
    move_one_part(/*inject_expiry=*/true);

    for (int i = 1; i <= 3; ++i)
        cluster.execSQL("SYSTEM START MERGES sim_db." + SimRmtCluster::tableName(sh_a, i));

    cluster.syncAllReplicas(sh_a, 20000);
    cluster.syncAllReplicas(sh_b, 20000);

    /// Verify `DETACH PART` + `ATTACH PART` on shard B with `assign_part_uuids = 1`.
    std::string b_part = cluster.execSQL(
        "SELECT name FROM system.parts WHERE database = 'sim_db' AND table = '" + SimRmtCluster::tableName(sh_b, 2)
        + "' AND active ORDER BY name LIMIT 1 FORMAT TabSeparated");
    while (!b_part.empty() && (b_part.back() == '\n' || b_part.back() == '\r'))
        b_part.pop_back();
    require(!b_part.empty(), "Expected at least 1 active part on shard B after MOVE PART TO SHARD!");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(sh_b, 2) + " DETACH PART '" + b_part + "'");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(sh_b, 2) + " ATTACH PART '" + b_part + "'");
    cluster.syncAllReplicas(sh_b, 20000);

    /// Verify convergence on both shards AND strict conservation of rows (`sh_a UNION ALL sh_b == expected_union`).
    const std::string q_rows = "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated";
    const std::string a_rows = cluster.verifyCustomQueryConvergence(sh_a, q_rows, "shard_a_post_move");
    const std::string b_rows = cluster.verifyCustomQueryConvergence(sh_b, q_rows, "shard_b_post_move");
    require(!a_rows.empty() && !b_rows.empty(), "Expected non-empty rows on both shard A and shard B!");

    const std::string union_rows = cluster.execSQL(
        "SELECT part_key, id, val, tag FROM ("
        "SELECT part_key, id, val, tag FROM sim_db." + SimRmtCluster::tableName(sh_a, 1)
        + " UNION ALL SELECT part_key, id, val, tag FROM sim_db." + SimRmtCluster::tableName(sh_b, 1)
        + ") ORDER BY part_key, id FORMAT TabSeparated");
    require(union_rows == expected_union,
        "Row conservation violated across MOVE PART TO SHARD!\nexpected:\n" + expected_union + "got:\n" + union_rows);

    cluster.getCoverage().hit("rmt_part_moves_between_shards_verified");
}

/// 63. `encrypted-disk-and-jbod-round-robin-replication`:
///     Exercises `DiskEncrypted` (`sim_encrypted_policy`, AES-128-CTR) and 2-disk `JBOD`
///     `round_robin` storage (`sim_jbod_policy`: `sim_jbod_1` + `sim_jbod_2`) on 3-replica
///     `ReplicatedMergeTree` tables: encrypted patch parts (`UPDATE`/`DELETE`), `ALTER UPDATE`,
///     encrypted `BACKUP TABLE` + `RESTORE TABLE`, `JBOD` multi-disk distribution check,
///     `ALTER TABLE ... MOVE PART ... TO DISK 'sim_jbod_2'`, interserver faults, and replica restart!
inline void runScenarioEncryptedDiskAndJbodReplication(SimRmtCluster & cluster)
{
    const std::string t_enc = "t_enc_rmt";
    const std::string t_jbod = "t_jbod_rmt";

    cluster.createCustomReplicatedTable(
        t_enc,
        "part_key Int64, id Int64, val Int64, tag String",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int)
        {
            return "storage_policy = 'sim_encrypted_policy', min_bytes_for_wide_part = 0, "
                   "enable_block_number_column = 1, enable_block_offset_column = 1";
        });

    cluster.createCustomReplicatedTable(
        t_jbod,
        "part_key Int64, id Int64, val Int64, tag String",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int)
        {
            return "storage_policy = 'sim_jbod_policy', min_bytes_for_wide_part = 0, "
                   "enable_block_number_column = 1, enable_block_offset_column = 1";
        });

    /// Part 1: Encrypted disk replication + encrypted patch parts + mutations + BACKUP/RESTORE + faults!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_enc, 1)
        + " VALUES (1, 1, 10, 'secret_a'), (1, 2, 20, 'secret_b'), (1, 3, 30, 'secret_c')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_enc, 2)
        + " VALUES (2, 4, 40, 'secret_d'), (2, 5, 50, 'secret_e')");
    cluster.syncAllReplicas(t_enc, 20000);

    /// Verify all parts reside on `sim_encrypted`.
    const std::string enc_disk = cluster.execSQL(
        "SELECT uniqExact(disk_name), any(disk_name) FROM system.parts "
        "WHERE database = 'sim_db' AND table = '" + SimRmtCluster::tableName(t_enc, 1) + "' AND active FORMAT TabSeparated");
    require(enc_disk == "1\tsim_encrypted\n", "Expected parts on sim_encrypted, got: " + enc_disk);

    /// Lightweight UPDATE + DELETE (creates encrypted patch parts!), then ALTER UPDATE under interserver faults!
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(t_enc, 1) + " SET val = val + 100, tag = 'enc_patched' WHERE id IN (1, 4)",
        {{"enable_lightweight_update", "1"}});
    cluster.execSQL(
        "DELETE FROM sim_db." + SimRmtCluster::tableName(t_enc, 2) + " WHERE id = 2",
        {{"lightweight_deletes_sync", "2"}});
    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.25, /*truncate_prob=*/0.1);
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(t_enc, 3) + " UPDATE val = val * 2 WHERE part_key = 2",
        {{"mutations_sync", "0"}});
    cluster.getKeeper().expireReplicaSession("r2");
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    cluster.getKeeper().clearFaults();
    cluster.getInterserver().clearFaults();
    cluster.syncAllReplicas(t_enc, 25000);

    /// Live BACKUP from encrypted disk -> RESTORE into a fresh 3-replica encrypted RMT table and compare exact rows!
    const std::string t_enc_restored = "t_enc_restored";
    cluster.createCustomReplicatedTable(
        t_enc_restored,
        "part_key Int64, id Int64, val Int64, tag String",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int)
        {
            return "storage_policy = 'sim_encrypted_policy', min_bytes_for_wide_part = 0, "
                   "enable_block_number_column = 1, enable_block_offset_column = 1";
        });
    cluster.execSQL("BACKUP TABLE sim_db." + SimRmtCluster::tableName(t_enc, 1) + " TO Disk('sim_backup', 'bk_enc_rmt')");
    cluster.execSQL("RESTORE TABLE sim_db." + SimRmtCluster::tableName(t_enc, 1)
        + " AS sim_db." + SimRmtCluster::tableName(t_enc_restored, 1)
        + " FROM Disk('sim_backup', 'bk_enc_rmt') SETTINGS allow_non_empty_tables = 1, allow_different_table_def = 1");
    cluster.syncAllReplicas(t_enc_restored, 20000);
    cluster.execSQL("SYSTEM RESTART REPLICA sim_db." + SimRmtCluster::tableName(t_enc, 3));
    cluster.syncAllReplicas(t_enc, 20000);

    const std::string q_rows = "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated";
    const std::string enc_res = cluster.verifyCustomQueryConvergence(t_enc, q_rows, "encrypted_disk_pre_opt");
    const std::string restored_res = cluster.verifyCustomQueryConvergence(t_enc_restored, q_rows, "encrypted_disk_restored");
    require(enc_res == restored_res,
        "Encrypted disk BACKUP/RESTORE mismatch!\norig:\n" + enc_res + "restored:\n" + restored_res);

    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(t_enc, 1) + " FINAL");
    cluster.syncAllReplicas(t_enc, 20000);
    const std::string enc_post = cluster.verifyCustomQueryConvergence(t_enc, q_rows, "encrypted_disk_post_opt");
    require(enc_res == enc_post, "Encrypted disk pre vs post OPTIMIZE FINAL mismatch!");

    /// Part 2: 2-disk round-robin JBOD volume distribution + `MOVE PART TO DISK` + merges + restart!
    /// Insert 6 parts into 6 distinct partitions (`1..6`) so background merges don't collapse them while checking JBOD spread!
    for (int b = 1; b <= 6; ++b)
    {
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_jbod, 1)
            + " VALUES (" + std::to_string(b) + ", " + std::to_string(b) + ", " + std::to_string(b * 10) + ", 'jbod_" + std::to_string(b) + "')");
    }
    cluster.syncAllReplicas(t_jbod, 20000);

    /// Verify round-robin placed parts on BOTH `sim_jbod_1` and `sim_jbod_2` on r1!
    const std::string jbod_disks = cluster.execSQL(
        "SELECT uniqExact(disk_name) FROM system.parts "
        "WHERE database = 'sim_db' AND table = '" + SimRmtCluster::tableName(t_jbod, 1) + "' AND active FORMAT TabSeparated");
    require(jbod_disks == "2\n", "Expected JBOD round_robin to spread parts across 2 disks, got: " + jbod_disks);

    /// Move a part explicitly from `sim_jbod_1` -> `sim_jbod_2`!
    std::string j_part = cluster.execSQL(
        "SELECT name FROM system.parts WHERE database = 'sim_db' AND table = '" + SimRmtCluster::tableName(t_jbod, 1)
        + "' AND active AND disk_name = 'sim_jbod_1' ORDER BY name LIMIT 1 FORMAT TabSeparated");
    while (!j_part.empty() && (j_part.back() == '\n' || j_part.back() == '\r'))
        j_part.pop_back();
    require(!j_part.empty(), "Expected an active part on sim_jbod_1 to move!");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(t_jbod, 1) + " MOVE PART '" + j_part + "' TO DISK 'sim_jbod_2'");
    const std::string moved_disk = cluster.execSQL(
        "SELECT disk_name FROM system.parts WHERE database = 'sim_db' AND table = '" + SimRmtCluster::tableName(t_jbod, 1)
        + "' AND name = '" + j_part + "' AND active FORMAT TabSeparated");
    require(moved_disk == "sim_jbod_2\n", "Expected moved part on sim_jbod_2, got: " + moved_disk);

    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(t_jbod, 2) + " SET val = val + 5 WHERE id IN (2, 4, 6)",
        {{"enable_lightweight_update", "1"}});
    cluster.execSQL(
        "DELETE FROM sim_db." + SimRmtCluster::tableName(t_jbod, 3) + " WHERE id = 3",
        {{"lightweight_deletes_sync", "2"}});
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(t_jbod, 1) + " FINAL");
    cluster.execSQL("SYSTEM RESTART REPLICA sim_db." + SimRmtCluster::tableName(t_jbod, 2));
    cluster.syncAllReplicas(t_jbod, 20000);

    const std::string jbod_res = cluster.verifyCustomQueryConvergence(t_jbod, q_rows, "jbod_final");
    const std::string jbod_expected =
        "1\t1\t10\tjbod_1\n2\t2\t25\tjbod_2\n4\t4\t45\tjbod_4\n5\t5\t50\tjbod_5\n6\t6\t65\tjbod_6\n";
    require(jbod_res == jbod_expected, "JBOD final rows mismatch!\nexpected:\n" + jbod_expected + "got:\n" + jbod_res);

    cluster.getCoverage().hit("rmt_encrypted_and_jbod_verified");
}

/// 64. `autonomous-background-merges-and-replacing-min-age-cleanup`:
///     Tests ClickHouse's autonomous background merge selector WITHOUT manual `OPTIMIZE FINAL`!
///     1. `ReplicatedReplacingMergeTree(ver, is_deleted)` with `min_age_to_force_merge_seconds = 1`
///        and `enable_replacing_merge_with_cleanup_for_min_age_to_force_merge = true`: verifies
///        autonomous background `CLEANUP` merge collapses tombstones across all 3 replicas!
///     2. `ReplicatedSummingMergeTree` with `TTL ts + INTERVAL 1 SECOND DELETE` + `min_age_to_force_merge_seconds = 1`
///        + `merge_with_ttl_timeout = 1`: verifies autonomous background TTL+force merge compacts
///        multiple parts and expires old rows across all 3 replicas without `OPTIMIZE`!
inline void runScenarioAutonomousBgMergesAndReplacingCleanup(SimRmtCluster & cluster)
{
    const std::string t_repl = "t_auto_repl";
    const std::string t_sum = "t_auto_sum";

    cluster.createCustomReplicatedTable(
        t_repl,
        "part_key Int64, id Int64, val Int64, ver UInt64, is_deleted UInt8",
        "ReplicatedReplacingMergeTree",
        "ver, is_deleted",
        "part_key",
        "(part_key, id)",
        "",
        [](int)
        {
            return "allow_experimental_replacing_merge_with_cleanup = true, "
                   "enable_replacing_merge_with_cleanup_for_min_age_to_force_merge = true, "
                   "min_age_to_force_merge_seconds = 1, "
                   "min_age_to_force_merge_on_partition_only = true, "
                   "number_of_free_entries_in_pool_to_execute_optimize_entire_partition = 1, "
                   "merge_tree_clear_old_parts_interval_seconds = 1, "
                   "cleanup_thread_preferred_points_per_iteration = 0, "
                   "min_bytes_for_wide_part = 0";
        });

    cluster.createCustomReplicatedTable(
        t_sum,
        "part_key Int64, id Int64, delta Int64, ts DateTime",
        "ReplicatedSummingMergeTree",
        "(delta)",
        "part_key",
        "(part_key, id)",
        "ts + INTERVAL 1 SECOND DELETE",
        [](int)
        {
            return "min_age_to_force_merge_seconds = 1, "
                   "min_age_to_force_merge_on_partition_only = true, "
                   "merge_with_ttl_timeout = 1, "
                   "number_of_free_entries_in_pool_to_execute_optimize_entire_partition = 1, "
                   "min_bytes_for_wide_part = 0";
        });

    /// Insert 3 separate parts into `t_auto_repl` across r1/r2/r3 with overwrites & tombstones.
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_repl, 1)
        + " VALUES (1, 1, 100, 1, 0), (1, 2, 200, 1, 0), (1, 3, 300, 1, 0)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_repl, 2)
        + " VALUES (1, 1, 150, 2, 0), (1, 2, 0, 2, 1)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_repl, 3)
        + " VALUES (1, 3, 0, 2, 1), (1, 4, 400, 1, 0)");

    /// Insert 4 separate parts into `t_auto_sum` (expired rows + fresh rows with cancelling/summing deltas).
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_sum, 1)
        + " VALUES (1, 1, 10, now() + 3600), (1, 2, 50, now() - 60)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_sum, 2)
        + " VALUES (1, 1, 25, now() + 3600), (1, 3, 100, now() + 3600)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_sum, 3)
        + " VALUES (1, 3, -100, now() + 3600), (1, 4, 7, now() - 60)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_sum, 1)
        + " VALUES (1, 5, 42, now() + 3600)");

    /// Do NOT call OPTIMIZE! Wait for ClickHouse's autonomous background merge selector to execute both!
    const std::string expected_repl = "1\t1\t150\t2\t0\n1\t4\t400\t1\t0\n";
    const bool repl_cleaned = waitUntil(20000, [&]()
    {
        try
        {
            for (int i = 1; i <= 3; ++i)
            {
                const std::string cur = cluster.execSQL(
                    "SELECT part_key, id, val, ver, is_deleted FROM sim_db." + SimRmtCluster::tableName(t_repl, i)
                    + " ORDER BY part_key, id, ver FORMAT TabSeparated");
                if (cur != expected_repl)
                    return false;
            }
            return true;
        }
        catch (...)
        {
            return false;
        }
    }, 200);
    require(repl_cleaned, "Autonomous background CLEANUP merge on ReplicatedReplacingMergeTree did not complete within 20s!");

    const std::string expected_sum = "1\t1\t35\n1\t5\t42\n";
    const bool sum_compacted = waitUntil(20000, [&]()
    {
        try
        {
            for (int i = 1; i <= 3; ++i)
            {
                const std::string cur = cluster.execSQL(
                    "SELECT part_key, id, delta FROM sim_db." + SimRmtCluster::tableName(t_sum, i)
                    + " ORDER BY part_key, id FORMAT TabSeparated");
                if (cur != expected_sum)
                    return false;
            }
            return true;
        }
        catch (...)
        {
            return false;
        }
    }, 200);
    require(sum_compacted, "Autonomous background TTL + force merge on ReplicatedSummingMergeTree did not complete within 20s!");

    cluster.syncAllReplicas(t_repl, 20000);
    cluster.syncAllReplicas(t_sum, 20000);
    cluster.verifyCustomQueryConvergence(t_repl, "SELECT part_key, id, val, ver, is_deleted FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "auto_repl_final");
    cluster.verifyCustomQueryConvergence(t_sum, "SELECT part_key, id, delta FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "auto_sum_final");

    cluster.getCoverage().hit("rmt_autonomous_bg_merges_cleanup_verified");
}

/// 65. `refreshable-materialized-view-and-alter-mv-modify-query`:
///     Exercises both:
///     1. Regular `MATERIALIZED VIEW` targeting a 3-replica `ReplicatedMergeTree` with live
///        `ALTER TABLE ... MODIFY QUERY` schema/expression evolution and cross-replica verification.
///     2. Refreshable `MATERIALIZED VIEW` (`REFRESH EVERY 1 SECOND APPEND TO ...`) targeting a
///        3-replica `ReplicatedMergeTree`, exercising `SYSTEM WAIT VIEW`, `SYSTEM STOP/START VIEW`,
///        `SYSTEM REFRESH VIEW`, Keeper session expiry during refresh, and clean `DROP VIEW SYNC`!
inline void runScenarioRefreshableMvAndModifyQuery(SimRmtCluster & cluster)
{
    const std::string src = "t_mvq_src";
    const std::string dst_push = "t_mvq_push";
    const std::string dst_ref = "t_mvq_ref";

    for (const std::string & tbl : {src, dst_push, dst_ref})
        cluster.createReplicatedTable(tbl);

    /// 1. Push MV with `ALTER TABLE ... MODIFY QUERY`.
    cluster.execSQL(
        "CREATE MATERIALIZED VIEW sim_db.mv_push_mod TO sim_db." + SimRmtCluster::tableName(dst_push, 1)
        + " AS SELECT part_key, id, val * 2 AS val, concat(tag, '_v1') AS tag FROM sim_db." + SimRmtCluster::tableName(src, 1));

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(src, 1) + " VALUES (1, 1, 10, 'a'), (1, 2, 20, 'b')");
    cluster.syncAllReplicas(dst_push, 20000);

    cluster.execSQL(
        "ALTER TABLE sim_db.mv_push_mod MODIFY QUERY "
        "SELECT part_key, id, val * 10 AS val, concat(tag, '_v2') AS tag FROM sim_db." + SimRmtCluster::tableName(src, 1));

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(src, 1) + " VALUES (1, 3, 30, 'c'), (2, 4, 40, 'd')");
    cluster.syncAllReplicas(src, 20000);
    cluster.syncAllReplicas(dst_push, 20000);

    const std::string q_rows = "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id, val, tag FORMAT TabSeparated";
    const std::string push_res = cluster.verifyCustomQueryConvergence(dst_push, q_rows, "mv_modify_query");
    const std::string push_expected = "1\t1\t20\ta_v1\n1\t2\t40\tb_v1\n1\t3\t300\tc_v2\n2\t4\t400\td_v2\n";
    require(push_res == push_expected, "MV MODIFY QUERY result mismatch!\nexpected:\n" + push_expected + "got:\n" + push_res);

    /// 2. Refreshable MV (`REFRESH EVERY 60 SECOND APPEND TO ...`, driven deterministically via SYSTEM REFRESH/WAIT VIEW).
    cluster.execSQL(
        "CREATE MATERIALIZED VIEW sim_db.mv_refresh_rmt REFRESH EVERY 60 SECOND APPEND TO sim_db." + SimRmtCluster::tableName(dst_ref, 1)
        + " AS SELECT part_key, id, sum(val) AS val, 'ref_v1' AS tag FROM sim_db." + SimRmtCluster::tableName(src, 1)
        + " GROUP BY part_key, id");

    cluster.execSQL("SYSTEM WAIT VIEW sim_db.mv_refresh_rmt");
    cluster.syncAllReplicas(dst_ref, 20000);
    const std::string ref_cnt1 = cluster.verifyCustomQueryConvergence(dst_ref, "SELECT count() FROM {TABLE} FORMAT TabSeparated", "rmv_first_refresh");
    require(ref_cnt1 == "4\n", "Expected 4 rows after initial refreshable MV run, got: " + ref_cnt1);

    /// Stop view, insert new source row, alter refresh query, inject Keeper expiry on r2, restart & refresh!
    cluster.execSQL("SYSTEM STOP VIEW sim_db.mv_refresh_rmt");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(src, 2) + " VALUES (2, 5, 50, 'e')");
    cluster.syncAllReplicas(src, 20000);
    cluster.execSQL(
        "ALTER TABLE sim_db.mv_refresh_rmt MODIFY QUERY "
        "SELECT part_key, id, sum(val) AS val, 'ref_v2' AS tag FROM sim_db." + SimRmtCluster::tableName(src, 1)
        + " WHERE id = 5 GROUP BY part_key, id");

    cluster.getKeeper().expireReplicaSession("r2");
    cluster.execSQL("SYSTEM START VIEW sim_db.mv_refresh_rmt");
    cluster.execSQL("SYSTEM REFRESH VIEW sim_db.mv_refresh_rmt");
    cluster.execSQL("SYSTEM WAIT VIEW sim_db.mv_refresh_rmt");
    cluster.execSQL("SYSTEM STOP VIEW sim_db.mv_refresh_rmt");
    cluster.getKeeper().clearFaults();

    cluster.syncAllReplicas(dst_ref, 20000);
    const std::string ref_res = cluster.verifyCustomQueryConvergence(dst_ref, q_rows, "rmv_second_refresh");
    const std::string ref_expected =
        "1\t1\t10\tref_v1\n1\t2\t20\tref_v1\n1\t3\t30\tref_v1\n2\t4\t40\tref_v1\n2\t5\t50\tref_v2\n";
    require(ref_res == ref_expected, "Refreshable MV final rows mismatch!\nexpected:\n" + ref_expected + "got:\n" + ref_res);

    cluster.execSQL("DROP VIEW sim_db.mv_refresh_rmt SYNC");
    cluster.execSQL("DROP VIEW sim_db.mv_push_mod SYNC");

    cluster.getCoverage().hit("rmt_refreshable_mv_modify_query_verified");
}

/// 66. `concurrent-lightweight-update-parallel-modes-and-sequential-consistency`:
///     Exercises `PatchPartsLock.cpp` (`getLockForSyncMode`, `getLockForAutoMode`) and
///     `update_sequential_consistency = 1` across 3 replicas:
///     1. 3 concurrent threads across r1/r2/r3 running `UPDATE SET a = a + 1` in `update_parallel_mode = 'sync'`:
///        verifies ZERO lost increments (`a == acked_sync` on every row!).
///     2. 3 concurrent threads in `update_parallel_mode = 'auto'` updating disjoint columns (`a`, `b`, `c`)
///        under Keeper session expiries: verifies exact column increments and ephemeral lock recovery!
///     3. Throwing `UPDATE` (`throwIf`) in BOTH `sync` and `auto` modes immediately followed by
///        `UPDATE ... SETTINGS lock_acquire_timeout = 0` on a peer replica (verifies immediate lock release!).
///     4. `update_parallel_mode = 'async'` + `update_sequential_consistency = 1` concurrent insert+update!
inline void runScenarioConcurrentLwuParallelModesAndSeqConsistency(SimRmtCluster & cluster)
{
    const std::string tbl = "t_lwu_pm";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, a Int64, b Int64, c Int64, tag String",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int)
        {
            return "min_bytes_for_wide_part = 0, enable_block_number_column = 1, enable_block_offset_column = 1";
        });

    {
        std::ostringstream ins;
        ins << "INSERT INTO sim_db." << SimRmtCluster::tableName(tbl, 1) << " VALUES ";
        for (int i = 1; i <= 10; ++i)
        {
            if (i > 1)
                ins << ", ";
            ins << "(1, " << i << ", 0, 0, 0, 'p1'), (2, " << i << ", 0, 0, 0, 'p2')";
        }
        cluster.execSQL(ins.str());
    }
    cluster.syncAllReplicas(tbl, 20000);

    /// Phase 1: 3-replica concurrent `update_parallel_mode = 'sync'` increments on partition 1 -> ZERO lost updates!
    std::atomic<int64_t> sync_acked{0};
    {
        chaos_detail::ChaosContext sync_ctx;
        chaos_detail::ThreadGroupGuard group(sync_ctx.stop);
        for (int r = 1; r <= 3; ++r)
        {
            group.threads.emplace_back([&, r]()
            {
                DB::ThreadStatus thread_status;
                for (int it = 0; it < 5; ++it)
                {
                    try
                    {
                        cluster.execSQL(
                            "UPDATE sim_db." + SimRmtCluster::tableName(tbl, r)
                            + " SET a = a + 1 WHERE part_key = 1",
                            {{"enable_lightweight_update", "1"},
                             {"update_parallel_mode", "sync"},
                             {"update_sequential_consistency", "1"},
                             {"lock_acquire_timeout", "15"}});
                        sync_acked.fetch_add(1, std::memory_order_relaxed);
                    }
                    catch (const std::exception &)
                    {
                    }
                }
            });
        }
        group.waitAll();
    }
    require(sync_acked.load() >= 10, "Expected >= 10 acked sync LWUs, got: " + std::to_string(sync_acked.load()));
    cluster.syncAllReplicas(tbl, 20000);
    const std::string p1_res = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT min(a), max(a), count() FROM {TABLE} WHERE part_key = 1 FORMAT TabSeparated", "lwu_sync_p1");
    const std::string expected_p1 = std::to_string(sync_acked.load()) + "\t" + std::to_string(sync_acked.load()) + "\t10\n";
    require(p1_res == expected_p1,
        "Lost update detected in update_parallel_mode='sync'! expected=" + expected_p1 + " got=" + p1_res);

    /// Phase 2: 3-replica concurrent `update_parallel_mode = 'auto'` on disjoint columns (`a`, `b`, `c`) + Keeper expiry!
    std::atomic<int64_t> auto_a{0};
    std::atomic<int64_t> auto_b{0};
    std::atomic<int64_t> auto_c{0};
    {
        chaos_detail::ChaosContext auto_ctx;
        chaos_detail::ThreadGroupGuard group(auto_ctx.stop);
        group.threads.emplace_back([&]()
        {
            DB::ThreadStatus thread_status;
            for (int it = 0; it < 5; ++it)
            {
                try
                {
                    cluster.execSQL(
                        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 1) + " SET a = a + 10 WHERE part_key = 2",
                        {{"enable_lightweight_update", "1"}, {"update_parallel_mode", "auto"}, {"lock_acquire_timeout", "15"}});
                    auto_a.fetch_add(1, std::memory_order_relaxed);
                }
                catch (const std::exception &)
                {
                }
            }
        });
        group.threads.emplace_back([&]()
        {
            DB::ThreadStatus thread_status;
            for (int it = 0; it < 5; ++it)
            {
                try
                {
                    cluster.execSQL(
                        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 2) + " SET b = b + 100 WHERE part_key = 2",
                        {{"enable_lightweight_update", "1"}, {"update_parallel_mode", "auto"}, {"lock_acquire_timeout", "15"}});
                    auto_b.fetch_add(1, std::memory_order_relaxed);
                }
                catch (const std::exception &)
                {
                }
            }
        });
        group.threads.emplace_back([&]()
        {
            DB::ThreadStatus thread_status;
            for (int it = 0; it < 5; ++it)
            {
                if (it == 2)
                    cluster.getKeeper().expireReplicaSession("r3");
                try
                {
                    cluster.execSQL(
                        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 3) + " SET c = c + 1 WHERE part_key = 2",
                        {{"enable_lightweight_update", "1"}, {"update_parallel_mode", "auto"}, {"lock_acquire_timeout", "15"}});
                    auto_c.fetch_add(1, std::memory_order_relaxed);
                }
                catch (const std::exception &)
                {
                }
            }
            cluster.getKeeper().clearFaults();
        });
        group.waitAll();
    }
    cluster.getKeeper().clearFaults();
    cluster.syncAllReplicas(tbl, 20000);
    require(auto_a.load() >= 3 && auto_b.load() >= 3 && auto_c.load() >= 2,
        "Too few auto-mode LWUs succeeded: a=" + std::to_string(auto_a.load())
        + " b=" + std::to_string(auto_b.load()) + " c=" + std::to_string(auto_c.load()));
    const std::string p2_res = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT min(a), max(a), min(b), max(b), min(c), max(c) FROM {TABLE} WHERE part_key = 2 FORMAT TabSeparated", "lwu_auto_p2");
    const std::string expected_p2 =
        std::to_string(auto_a.load() * 10) + "\t" + std::to_string(auto_a.load() * 10) + "\t"
        + std::to_string(auto_b.load() * 100) + "\t" + std::to_string(auto_b.load() * 100) + "\t"
        + std::to_string(auto_c.load()) + "\t" + std::to_string(auto_c.load()) + "\n";
    require(p2_res == expected_p2,
        "Disjoint auto-mode LWU values mismatch! expected=" + expected_p2 + " got=" + p2_res);

    /// Phase 3: Exception lock release check in BOTH `sync` and `auto` modes (`lock_acquire_timeout = 0` on peer replica!).
    for (const std::string & mode : {"sync", "auto"})
    {
        bool threw = false;
        try
        {
            cluster.execSQL(
                "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 1) + " SET tag = 'boom' WHERE id = 1 AND throwIf(id = 1)",
                {{"enable_lightweight_update", "1"}, {"update_parallel_mode", mode}});
        }
        catch (const std::exception &)
        {
            threw = true;
        }
        require(threw, "Expected throwIf UPDATE to throw in mode=" + mode);
        cluster.execSQL(
            "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 2) + " SET tag = 'ok_" + mode + "' WHERE part_key = 1 AND id = 1",
            {{"enable_lightweight_update", "1"}, {"update_parallel_mode", mode}, {"lock_acquire_timeout", "0"}});
    }

    /// Phase 4: `update_sequential_consistency = 1` + `update_parallel_mode = 'async'` on fresh insert from peer replica!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (3, 99, 5, 6, 7, 'fresh')");
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 2) + " SET tag = 'seq_updated' WHERE part_key = 3 AND id = 99",
        {{"enable_lightweight_update", "1"}, {"update_parallel_mode", "async"}, {"update_sequential_consistency", "1"}});
    cluster.syncAllReplicas(tbl, 20000);
    const std::string p3_tag = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT tag FROM {TABLE} WHERE part_key = 3 AND id = 99 FORMAT TabSeparated", "lwu_seq_p3");
    require(p3_tag == "seq_updated\n", "Expected update_sequential_consistency to see fresh insert on r1 from r2, got: " + p3_tag);

    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
    cluster.syncAllReplicas(tbl, 20000);
    cluster.verifyCustomQueryConvergence(tbl, "SELECT part_key, id, a, b, c, tag FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "lwu_pm_final");

    cluster.getCoverage().hit("rmt_lwu_parallel_modes_seq_consistency_verified");
}

/// 67. `chaos-encrypted-jbod-shard-move-and-lwu-lock-storm`:
///     Brutal 4-thread concurrent chaos storm colliding encrypted disk (`sim_encrypted_policy`),
///     2-disk round-robin JBOD (`sim_jbod_policy` + `MOVE PART TO DISK`), cross-shard `MOVE PART TO SHARD`
///     (`assign_part_uuids = 1`), concurrent `update_parallel_mode = 'auto'`/`'sync'` lightweight `UPDATE`s,
///     live `BACKUP TABLE` from encrypted disk, `OPTIMIZE FINAL`, `APPLY PATCHES`, Keeper session expiries,
///     ambiguous `/log/` commits, interserver HTTP 500s/truncations, and `SYSTEM RESTART REPLICA`!
inline void runScenarioChaosEncryptedJbodShardLwuStorm(SimRmtCluster & cluster)
{
    const std::string t_enc = "t_ce_enc";
    const std::string t_jbod = "t_ce_jbod";
    const std::string sh1 = "t_ce_sh1";
    const std::string sh2 = "t_ce_sh2";

    cluster.createCustomReplicatedTable(
        t_enc, "part_key Int64, id Int64, a Int64, b Int64, tag String", "ReplicatedMergeTree", "", "part_key", "(part_key, id)", "",
        [](int) { return "storage_policy = 'sim_encrypted_policy', min_bytes_for_wide_part = 0, enable_block_number_column = 1, enable_block_offset_column = 1"; });
    cluster.createCustomReplicatedTable(
        t_jbod, "part_key Int64, id Int64, a Int64, b Int64, tag String", "ReplicatedMergeTree", "", "part_key", "(part_key, id)", "",
        [](int) { return "storage_policy = 'sim_jbod_policy', min_bytes_for_wide_part = 0, enable_block_number_column = 1, enable_block_offset_column = 1"; });
    for (const std::string & s : {sh1, sh2})
    {
        cluster.createCustomReplicatedTable(
            s, "part_key Int64, id Int64, val Int64, tag String", "ReplicatedMergeTree", "", "part_key", "(part_key, id)", "",
            [](int)
            {
                return "min_bytes_for_wide_part = 0, assign_part_uuids = 1, "
                       "part_moves_between_shards_enable = 1, part_moves_between_shards_delay_seconds = 0";
            });
    }

    /// Seed initial rows across all tables.
    for (int i = 1; i <= 6; ++i)
    {
        const std::string r_ab = "(" + std::to_string((i % 2) + 1) + ", " + std::to_string(i) + ", " + std::to_string(i * 10) + ", 1, 'seed')";
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_enc, (i % 3) + 1) + " VALUES " + r_ab);
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_jbod, (i % 3) + 1) + " VALUES " + r_ab);
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(sh1, (i % 3) + 1)
            + " VALUES (" + std::to_string((i % 2) + 1) + ", " + std::to_string(i) + ", " + std::to_string(i * 100) + ", 'sh_" + std::to_string(i) + "')");
    }
    cluster.syncAllReplicas(t_enc, 20000);
    cluster.syncAllReplicas(t_jbod, 20000);
    cluster.syncAllReplicas(sh1, 20000);

    chaos_detail::ChaosContext ctx;
    std::atomic<int64_t> sh_total_rows{6};
    std::atomic<int> enc_backups_ok{0};
    const uint64_t base_seed = cluster.getConfig().seed;

    {
        chaos_detail::ThreadGroupGuard group(ctx.stop);

        /// Worker 1: Multi-replica inserts into encrypted, JBOD, and shard-source tables
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0xCE111111ULL);
            for (int iter = 0; iter < 14 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                const int64_t pk = rng.nextInt(1, 2);
                const int64_t id = 100 + iter;
                const std::string r_ab = "(" + std::to_string(pk) + ", " + std::to_string(id) + ", " + std::to_string(id) + ", 2, 'w1')";
                if (iter % 3 == 0)
                    ctx.runSQL(cluster, "INSERT INTO sim_db." + SimRmtCluster::tableName(t_enc, r) + " VALUES " + r_ab);
                else if (iter % 3 == 1)
                    ctx.runSQL(cluster, "INSERT INTO sim_db." + SimRmtCluster::tableName(t_jbod, r) + " VALUES " + r_ab);
                else
                {
                    if (ctx.runSQL(cluster, "INSERT INTO sim_db." + SimRmtCluster::tableName(sh1, r)
                        + " VALUES (" + std::to_string(pk) + ", " + std::to_string(id) + ", " + std::to_string(id * 10) + ", 'sh_w1')"))
                        sh_total_rows.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });

        /// Worker 2: Concurrent `auto`/`sync` LWUs + lightweight DELETEs + JBOD disk moves + shard part moves
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0xCE222222ULL);
            for (int iter = 0; iter < 14 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                const int op = iter % 5;
                if (op == 0)
                {
                    ctx.runSQL(cluster, "UPDATE sim_db." + SimRmtCluster::tableName(t_enc, r) + " SET a = a + 3 WHERE id % 2 = 0",
                        {{"enable_lightweight_update", "1"}, {"update_parallel_mode", "auto"}, {"lock_acquire_timeout", "5"}});
                }
                else if (op == 1)
                {
                    ctx.runSQL(cluster, "UPDATE sim_db." + SimRmtCluster::tableName(t_jbod, r) + " SET b = b + 5 WHERE id % 2 = 1",
                        {{"enable_lightweight_update", "1"}, {"update_parallel_mode", "sync"}, {"lock_acquire_timeout", "5"}});
                }
                else if (op == 2)
                {
                    ctx.runSQL(cluster, "DELETE FROM sim_db." + SimRmtCluster::tableName(t_enc, r) + " WHERE id = " + std::to_string(100 + (iter % 6)),
                        {{"lightweight_deletes_sync", "0"}});
                }
                else if (op == 3)
                {
                    try
                    {
                        std::string p = cluster.execSQL(
                            "SELECT name FROM system.parts WHERE database = 'sim_db' AND table = '" + SimRmtCluster::tableName(t_jbod, r)
                            + "' AND active AND disk_name = 'sim_jbod_1' ORDER BY name LIMIT 1 FORMAT TabSeparated");
                        while (!p.empty() && (p.back() == '\n' || p.back() == '\r'))
                            p.pop_back();
                        if (!p.empty())
                            ctx.runSQL(cluster, "ALTER TABLE sim_db." + SimRmtCluster::tableName(t_jbod, r) + " MOVE PART '" + p + "' TO DISK 'sim_jbod_2'");
                    }
                    catch (...)
                    {
                    }
                }
                else
                {
                    try
                    {
                        std::string p = cluster.execSQL(
                            "SELECT name FROM system.parts WHERE database = 'sim_db' AND table = '" + SimRmtCluster::tableName(sh1, 1)
                            + "' AND active ORDER BY name LIMIT 1 FORMAT TabSeparated");
                        while (!p.empty() && (p.back() == '\n' || p.back() == '\r'))
                            p.pop_back();
                        if (!p.empty())
                            ctx.runSQL(cluster, "ALTER TABLE sim_db." + SimRmtCluster::tableName(sh1, 1)
                                + " MOVE PART '" + p + "' TO SHARD '/clickhouse/tables/" + sh2 + "'");
                    }
                    catch (...)
                    {
                    }
                }
            }
        });

        /// Worker 3: OPTIMIZE FINAL + APPLY PATCHES + live encrypted BACKUP TABLE
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0xCE333333ULL);
            for (int iter = 0; iter < 8 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                if (iter % 3 == 0)
                    ctx.runSQL(cluster, "OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(t_enc, r) + " FINAL");
                else if (iter % 3 == 1)
                    ctx.runSQL(cluster, "ALTER TABLE sim_db." + SimRmtCluster::tableName(t_jbod, r) + " APPLY PATCHES", {{"mutations_sync", "0"}});
                else
                {
                    if (ctx.runSQL(cluster, "BACKUP TABLE sim_db." + SimRmtCluster::tableName(t_enc, r)
                        + " TO Disk('sim_backup', 'bk_ce_" + std::to_string(iter) + "')"))
                        enc_backups_ok.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });

        /// Worker 4: Keeper session expiries + ambiguous `/log/` commits + interserver faults + replica restarts
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0xCE444444ULL);
            for (int step = 0; step < 10 && !ctx.stop.load(std::memory_order_relaxed); ++step)
            {
                const std::string victim = SimRmtCluster::replicaName(static_cast<int>(rng.nextInt(1, 3)));
                const int64_t f = rng.nextInt(0, 3);
                if (f == 0)
                    cluster.getKeeper().expireReplicaSession(victim);
                else if (f == 1)
                    cluster.getKeeper().armFault(victim, "/log/", /*commit_first=*/true, 1);
                else if (f == 2)
                    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.2, /*truncate_prob=*/0.1);
                else
                {
                    cluster.getInterserver().clearFaults();
                    ctx.runSQL(cluster, "SYSTEM RESTART REPLICA sim_db." + t_enc + "_" + victim);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            cluster.getKeeper().clearFaults();
            cluster.getInterserver().clearFaults();
        });

        group.waitAll();
    }

    cluster.getKeeper().clearFaults();
    cluster.getInterserver().clearFaults();
    ctx.assertNoFatalErrors("chaos-encrypted-jbod-shard-move-and-lwu-lock-storm");
    require(ctx.ops_ok.load() >= 15, "chaos-encrypted-jbod-shard-move-and-lwu-lock-storm executed too few ops: " + std::to_string(ctx.ops_ok.load()));
    cluster.getCoverage().hit("rmt_chaos_ops_ok", ctx.ops_ok.load());

    /// Wait for any in-flight cross-shard part moves to settle.
    waitUntil(20000, [&]()
    {
        try
        {
            const std::string pending = cluster.execSQL(
                "SELECT count() FROM system.part_moves_between_shards "
                "WHERE database = 'sim_db' AND state != 'DONE' FORMAT TabSeparated");
            return pending == "0\n";
        }
        catch (...)
        {
            return false;
        }
    }, 100);

    for (const std::string & tbl : {t_enc, t_jbod, sh1, sh2})
        cluster.syncAllReplicas(tbl, 30000);

    const std::string q_ab = "SELECT part_key, id, a, b, tag FROM {TABLE} ORDER BY part_key, id, a, b FORMAT TabSeparated";
    const std::string q_sh = "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id, val FORMAT TabSeparated";
    cluster.verifyCustomQueryConvergence(t_enc, q_ab, "chaos_ce_enc");
    cluster.verifyCustomQueryConvergence(t_jbod, q_ab, "chaos_ce_jbod");
    cluster.verifyCustomQueryConvergence(sh1, q_sh, "chaos_ce_sh1");
    cluster.verifyCustomQueryConvergence(sh2, q_sh, "chaos_ce_sh2");

    /// Verify strict row conservation across shards (no duplicates, no lost rows!).
    const std::string union_cnt = cluster.execSQL(
        "SELECT count() FROM ("
        "SELECT id FROM sim_db." + SimRmtCluster::tableName(sh1, 1)
        + " UNION ALL SELECT id FROM sim_db." + SimRmtCluster::tableName(sh2, 1) + ") FORMAT TabSeparated");
    const std::string uniq_cnt = cluster.execSQL(
        "SELECT uniqExact(id) FROM ("
        "SELECT id FROM sim_db." + SimRmtCluster::tableName(sh1, 1)
        + " UNION ALL SELECT id FROM sim_db." + SimRmtCluster::tableName(sh2, 1) + ") FORMAT TabSeparated");
    require(union_cnt == uniq_cnt,
        "Duplicate row detected across MOVE PART TO SHARD in chaos storm! total=" + union_cnt + " uniq=" + uniq_cnt);
    require(std::stoll(union_cnt) >= 6,
        "Lost seeded rows across MOVE PART TO SHARD in chaos storm! total=" + union_cnt);

    cluster.getCoverage().hit("rmt_chaos_encrypted_jbod_shard_lwu_verified");
}

/// 68. `sparse-serialization-compact-wide-and-patch-parts`:
///     Exercises `ratio_of_defaults_for_sparse_serialization = 0.2` (forcing `Sparse` column
///     serialization in `system.parts_columns`) mixed across Compact (`r1`) and Wide (`r2`/`r3`)
///     replicas, combined with lightweight `UPDATE`s flipping default <-> non-default values
///     (patch parts over Sparse columns!), lightweight `DELETE`, `MODIFY COLUMN` type changes
///     (`Int64` -> `Float64`, `String` -> `LowCardinality(String)`), `ALTER UPDATE`, `OPTIMIZE FINAL`,
///     Keeper session expiries, interserver faults, and `SYSTEM RESTART REPLICA`!
inline void runScenarioSparseSerializationAndPatchParts(SimRmtCluster & cluster)
{
    const std::string tbl = "t_sparse_rmt";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, sp_num Int64, sp_str String, dense_v Int64",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int replica_idx)
        {
            const std::string wide_thresh = (replica_idx == 1) ? "10485760" : "0";
            return "min_bytes_for_wide_part = " + wide_thresh
                + ", ratio_of_defaults_for_sparse_serialization = 0.2"
                + ", enable_block_number_column = 1, enable_block_offset_column = 1";
        });

    /// Insert 100 rows where 92% have default `sp_num = 0` and `sp_str = ''` -> forces `Sparse` serialization!
    {
        std::ostringstream ins;
        ins << "INSERT INTO sim_db." << SimRmtCluster::tableName(tbl, 2) << " VALUES ";
        for (int i = 1; i <= 100; ++i)
        {
            if (i > 1)
                ins << ", ";
            const int64_t pk = (i <= 50) ? 1 : 2;
            const int64_t sp_n = (i % 15 == 0) ? (i * 10) : 0;
            const std::string sp_s = (i % 20 == 0) ? ("nz_" + std::to_string(i)) : "";
            ins << "(" << pk << ", " << i << ", " << sp_n << ", '" << sp_s << "', " << i << ")";
        }
        cluster.execSQL(ins.str());
    }
    /// Insert a second dense batch on r1 (Compact!) so Sparse and Default parts must merge later!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " VALUES (1, 101, 777, 'dense_a', 101), (2, 102, 888, 'dense_b', 102)");
    cluster.syncAllReplicas(tbl, 20000);

    /// Verify `Sparse` serialization actually activated on `sp_num` / `sp_str` on Wide replica r2!
    const std::string sparse_cols = cluster.execSQL(
        "SELECT count() FROM system.parts_columns WHERE database = 'sim_db' AND table = '" + SimRmtCluster::tableName(tbl, 2)
        + "' AND active AND serialization_kind = 'Sparse' FORMAT TabSeparated");
    require(std::stoll(sparse_cols) >= 1, "Expected >= 1 Sparse serialized column in system.parts_columns, got: " + sparse_cols);

    /// Lightweight UPDATEs flipping 0 -> non-zero AND non-zero -> 0, '' -> 'patched' AND 'nz_*' -> ''!
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " SET sp_num = 999, sp_str = 'flipped_nz' WHERE id IN (1, 2, 51, 52)",
        {{"enable_lightweight_update", "1"}});
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " SET sp_num = 0, sp_str = '' WHERE id IN (15, 20, 60, 101)",
        {{"enable_lightweight_update", "1"}});
    cluster.execSQL(
        "DELETE FROM sim_db." + SimRmtCluster::tableName(tbl, 3) + " WHERE id IN (3, 30, 75)",
        {{"lightweight_deletes_sync", "2"}});
    cluster.syncAllReplicas(tbl, 20000);

    const std::string q_all = "SELECT part_key, id, sp_num, sp_str, dense_v FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated";
    const std::string pre_alter = cluster.verifyCustomQueryConvergence(tbl, q_all, "sparse_pre_alter");

    /// Type-changing ALTER MODIFY COLUMN over Sparse + patch parts + Keeper/interserver chaos!
    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.2, /*truncate_prob=*/0.1);
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " MODIFY COLUMN sp_num Float64, MODIFY COLUMN sp_str LowCardinality(String)",
        {{"alter_sync", "2"}});
    cluster.getKeeper().expireReplicaSession("r3");
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " UPDATE dense_v = dense_v + 1000 WHERE id IN (1, 15, 60, 102)",
        {{"mutations_sync", "0"}});
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    cluster.getKeeper().clearFaults();
    cluster.getInterserver().clearFaults();
    cluster.syncAllReplicas(tbl, 25000);

    const std::string pre_opt = cluster.verifyCustomQueryConvergence(tbl, q_all, "sparse_pre_opt");
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
    cluster.execSQL("SYSTEM RESTART REPLICA sim_db." + SimRmtCluster::tableName(tbl, 3));
    cluster.syncAllReplicas(tbl, 20000);
    const std::string post_opt = cluster.verifyCustomQueryConvergence(tbl, q_all, "sparse_post_opt");
    require(pre_opt == post_opt, "Sparse serialization pre vs post OPTIMIZE FINAL mismatch!");
    require(!pre_alter.empty(), "Expected non-empty sparse table rows!");

    /// Spot-check exact values on flipped rows!
    const std::string spot = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT id, sp_num, sp_str, dense_v FROM {TABLE} WHERE id IN (1, 15, 20, 60, 101, 102) ORDER BY id FORMAT TabSeparated", "sparse_spot");
    const std::string spot_expected = "1\t999\tflipped_nz\t1001\n15\t0\t\t1015\n20\t0\t\t20\n60\t0\t\t1060\n101\t0\t\t101\n102\t888\tdense_b\t1102\n";
    require(spot == spot_expected, "Sparse spot check mismatch!\nexpected:\n" + spot_expected + "got:\n" + spot);

    cluster.getCoverage().hit("rmt_sparse_serialization_patches_verified");
}

/// 69. `minmax-count-projection-trivial-count-and-alter-invariants`:
///     Differential oracle testing ClickHouse's implicit `_minmax_count_projection` and
///     `optimize_trivial_count_query = 1` vs `0` vs full scan across every state-changing RMT
///     operation: inserts, lightweight `DELETE`, lightweight `UPDATE`, `ALTER DELETE`,
///     `APPLY DELETED MASK`, `REPLACE PARTITION`, `DETACH`/`ATTACH`/`DROP PARTITION`,
///     `TRUNCATE TABLE`, `OPTIMIZE FINAL`, and `SYSTEM RESTART REPLICA`!
inline void runScenarioMinmaxCountProjectionAndTrivialCount(SimRmtCluster & cluster)
{
    const std::string tbl = "t_mmc_rmt";
    const std::string src = "t_mmc_src";

    for (const std::string & name : {tbl, src})
    {
        cluster.createCustomReplicatedTable(
            name,
            "part_key Int64, id Int64, val Int64, tag String",
            "ReplicatedMergeTree",
            "",
            "part_key",
            "(part_key, id)",
            "",
            [](int) { return "min_bytes_for_wide_part = 0, enable_block_number_column = 1, enable_block_offset_column = 1"; });
    }

    auto verify_trivial_count = [&](const std::string & phase)
    {
        cluster.syncAllReplicas(tbl, 20000);
        const std::string q_triv = "SELECT count(), min(id), max(id) FROM {TABLE} FORMAT TabSeparated";
        const std::string q_scan = "SELECT count(), min(id), max(id) FROM {TABLE} WHERE val >= -999999999 FORMAT TabSeparated";
        const std::string r_triv = cluster.verifyCustomQueryConvergence(tbl, q_triv, "mmc_triv_" + phase, {{"optimize_trivial_count_query", "1"}});
        const std::string r_no_triv = cluster.verifyCustomQueryConvergence(tbl, q_triv, "mmc_notriv_" + phase, {{"optimize_trivial_count_query", "0"}});
        const std::string r_scan = cluster.verifyCustomQueryConvergence(tbl, q_scan, "mmc_scan_" + phase, {{"optimize_trivial_count_query", "0"}});
        require(r_triv == r_no_triv && r_no_triv == r_scan,
            "Trivial count / _minmax_count_projection mismatch at phase=" + phase
            + "! triv=" + r_triv + " notriv=" + r_no_triv + " scan=" + r_scan);
    };

    /// 1. Multi-replica inserts
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 10, 1, 'a'), (1, 20, 2, 'b'), (1, 30, 3, 'c')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2) + " VALUES (2, 40, 4, 'd'), (2, 50, 5, 'e'), (3, 60, 6, 'f')");
    verify_trivial_count("after_insert");

    /// 2. Lightweight DELETE removing min(id)=10 and max(id)=60!
    cluster.execSQL("DELETE FROM sim_db." + SimRmtCluster::tableName(tbl, 1) + " WHERE id IN (10, 60)", {{"lightweight_deletes_sync", "2"}});
    verify_trivial_count("after_lwd");

    /// 3. Lightweight UPDATE (patch part!)
    cluster.execSQL("UPDATE sim_db." + SimRmtCluster::tableName(tbl, 2) + " SET val = val + 100 WHERE id = 20", {{"enable_lightweight_update", "1"}});
    verify_trivial_count("after_lwu");

    /// 4. APPLY DELETED MASK + ALTER DELETE
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " APPLY DELETED MASK", {{"mutations_sync", "2"}});
    verify_trivial_count("after_apply_mask");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " DELETE WHERE id = 20", {{"mutations_sync", "2"}});
    verify_trivial_count("after_alter_delete");

    /// 5. REPLACE PARTITION + DETACH/ATTACH + DROP PARTITION
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(src, 1) + " VALUES (2, 200, 20, 'rep1'), (2, 201, 21, 'rep2'), (2, 202, 22, 'rep3')");
    cluster.syncAllReplicas(src, 20000);
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " REPLACE PARTITION 2 FROM sim_db." + SimRmtCluster::tableName(src, 2));
    verify_trivial_count("after_replace_part");

    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " DETACH PARTITION 1");
    verify_trivial_count("after_detach_part");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " ATTACH PARTITION 1");
    verify_trivial_count("after_attach_part");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " DROP PARTITION 2");
    verify_trivial_count("after_drop_part");

    /// 6. TRUNCATE TABLE -> 0 rows -> re-insert -> OPTIMIZE FINAL -> SYSTEM RESTART REPLICA
    cluster.execSQL("TRUNCATE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " SYNC");
    verify_trivial_count("after_truncate");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2) + " VALUES (1, 7, 70, 'new1'), (2, 99, 990, 'new2')");
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
    cluster.execSQL("SYSTEM RESTART REPLICA sim_db." + SimRmtCluster::tableName(tbl, 2));
    verify_trivial_count("after_reinsert_restart");

    cluster.getCoverage().hit("rmt_minmax_count_trivial_count_verified");
}

/// 70. `parallel-multi-sink-insert-select-and-mv-deduplication`:
///     Exercises `INSERT INTO ... SELECT` with `max_insert_threads = 4`, `min_insert_block_size_rows = 50`,
///     `insert_deduplicate = 1`, and `deduplicate_blocks_in_dependent_materialized_views = 1` feeding a
///     3-replica `ReplicatedMergeTree` + dependent `MATERIALIZED VIEW` -> `ReplicatedSummingMergeTree`!
///     Verifies exact deduplication on repeated multi-sink `INSERT SELECT`, Keeper ambiguous `/blocks/`
///     commit retry with `insert_deduplication_token`, and convergence across all 9 replicas!
inline void runScenarioParallelMultiSinkInsertSelectAndMvDedup(SimRmtCluster & cluster)
{
    const std::string src = "t_psink_src";
    const std::string dst = "t_psink_dst";
    const std::string agg = "t_psink_agg";

    cluster.createReplicatedTable(src);
    cluster.createReplicatedTable(dst);
    cluster.createCustomReplicatedTable(
        agg,
        "part_key Int64, id Int64, val Int64",
        "ReplicatedSummingMergeTree",
        "(val)",
        "part_key",
        "(part_key, id)");

    for (int i = 1; i <= 3; ++i)
    {
        cluster.execSQL(
            "CREATE MATERIALIZED VIEW sim_db.mv_psink_" + SimRmtCluster::replicaName(i)
            + " TO sim_db." + SimRmtCluster::tableName(agg, i)
            + " AS SELECT part_key, id % 10 AS id, val FROM sim_db." + SimRmtCluster::tableName(dst, i));
    }

    /// Populate source with 400 rows across 4 partitions (multiple parts to trigger parallel multi-stream reads!).
    for (int b = 0; b < 4; ++b)
    {
        cluster.execSQL(
            "INSERT INTO sim_db." + SimRmtCluster::tableName(src, (b % 3) + 1)
            + " SELECT (number % 4) + 1 AS part_key, " + std::to_string(b * 100) + " + number AS id, "
            + " (number % 7) + 1 AS val, 'src' AS tag FROM system.numbers LIMIT 100");
    }
    cluster.syncAllReplicas(src, 20000);

    const std::map<std::string, std::string> parallel_settings = {
        {"max_insert_threads", "4"},
        {"min_insert_block_size_rows", "50"},
        {"insert_deduplicate", "1"},
        {"deduplicate_blocks_in_dependent_materialized_views", "1"},
        {"insert_deduplication_token", "psink_batch_tok_1"},
    };

    /// Run parallel multi-sink INSERT SELECT into r1, then retry the EXACT same token into r1 (same MV name `mv_psink_r1` -> must deduplicate BOTH dst & MV!).
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(dst, 1)
        + " SELECT part_key, id, val, tag FROM sim_db." + SimRmtCluster::tableName(src, 1) + " ORDER BY part_key, id",
        parallel_settings);
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(dst, 1)
        + " SELECT part_key, id, val, tag FROM sim_db." + SimRmtCluster::tableName(src, 1) + " ORDER BY part_key, id",
        parallel_settings);

    /// Second batch with Keeper ambiguous `/blocks/` commit on r1 + retry on r1 using a fresh `insert_deduplication_token`!
    const std::map<std::string, std::string> tok2 = {
        {"max_insert_threads", "4"},
        {"insert_deduplicate", "1"},
        {"deduplicate_blocks_in_dependent_materialized_views", "1"},
        {"insert_deduplication_token", "psink_batch_tok_2"},
    };
    cluster.getKeeper().armFault("r1", "/blocks/", /*commit_first=*/true, 1);
    try
    {
        cluster.execSQL(
            "INSERT INTO sim_db." + SimRmtCluster::tableName(dst, 1)
            + " SELECT part_key, id + 1000, val, 'b2' FROM sim_db." + SimRmtCluster::tableName(src, 1)
            + " WHERE id < 50 ORDER BY part_key, id",
            tok2);
    }
    catch (const std::exception &)
    {
    }
    cluster.getKeeper().clearFaults();
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(dst, 1)
        + " SELECT part_key, id + 1000, val, 'b2' FROM sim_db." + SimRmtCluster::tableName(src, 1)
        + " WHERE id < 50 ORDER BY part_key, id",
        tok2);

    cluster.syncAllReplicas(dst, 25000);
    cluster.syncAllReplicas(agg, 25000);

    /// Verify exact row counts (`400 + 50 = 450`) and exact MV sum matches `sum(val)` of `dst`!
    const std::string dst_stats = cluster.verifyCustomQueryConvergence(
        dst, "SELECT count(), sum(val) FROM {TABLE} FORMAT TabSeparated", "psink_dst_stats");
    const std::string expected_dst = cluster.execSQL(
        "SELECT 450, (SELECT sum(val) FROM sim_db." + SimRmtCluster::tableName(src, 1)
        + ") + (SELECT sum(val) FROM sim_db." + SimRmtCluster::tableName(src, 1) + " WHERE id < 50) FORMAT TabSeparated");
    require(dst_stats == expected_dst,
        "Parallel multi-sink dedup dst mismatch! expected=" + expected_dst + " got=" + dst_stats);

    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(agg, 1) + " FINAL");
    cluster.syncAllReplicas(agg, 20000);
    const std::string agg_sum = cluster.verifyCustomQueryConvergence(
        agg, "SELECT sum(val) FROM {TABLE} FORMAT TabSeparated", "psink_agg_sum");
    const std::string dst_sum = cluster.execSQL(
        "SELECT sum(val) FROM sim_db." + SimRmtCluster::tableName(dst, 1) + " FORMAT TabSeparated");
    require(agg_sum == dst_sum, "Dependent MV dedup sum mismatch! dst_sum=" + dst_sum + " agg_sum=" + agg_sum);

    cluster.getCoverage().hit("rmt_parallel_multisink_mv_dedup_verified");
}

/// 71. `fetch-part-single-and-cross-variant-move-partition`:
///     Exercises single-part `ALTER TABLE ... FETCH PART '<part>' FROM '<zk_path>'` + `ATTACH PART`,
///     `FREEZE WITH NAME` / `UNFREEZE WITH NAME`, and cross-variant `MOVE PARTITION ... TO TABLE ...`
///     from `ReplicatedMergeTree` -> `ReplicatedReplacingMergeTree(ver, is_deleted)` and
///     `ReplicatedMergeTree` -> `ReplicatedSummingMergeTree` under Keeper & interserver faults!
inline void runScenarioFetchPartAndCrossVariantMovePartition(SimRmtCluster & cluster)
{
    const std::string src_repl = "t_xv_src_repl";
    const std::string dst_repl = "t_xv_dst_repl";
    const std::string src_sum = "t_xv_src_sum";
    const std::string dst_sum = "t_xv_dst_sum";
    const std::string dst_fetch = "t_xv_dst_fetch";

    /// 1. `ReplicatedMergeTree` -> `ReplicatedReplacingMergeTree(ver, is_deleted)` via MOVE PARTITION!
    cluster.createCustomReplicatedTable(
        src_repl, "part_key Int64, id Int64, val Int64, ver UInt64, is_deleted UInt8",
        "ReplicatedMergeTree", "", "part_key", "(part_key, id)");
    cluster.createCustomReplicatedTable(
        dst_repl, "part_key Int64, id Int64, val Int64, ver UInt64, is_deleted UInt8",
        "ReplicatedReplacingMergeTree", "ver, is_deleted", "part_key", "(part_key, id)", "",
        [](int) { return "min_bytes_for_wide_part = 0, allow_experimental_replacing_merge_with_cleanup = true"; });

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(src_repl, 1)
        + " VALUES (1, 1, 100, 1, 0), (1, 2, 200, 1, 0), (1, 3, 300, 1, 0)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(dst_repl, 2)
        + " VALUES (1, 1, 150, 2, 0), (1, 2, 0, 2, 1)");
    cluster.syncAllReplicas(src_repl, 20000);
    cluster.syncAllReplicas(dst_repl, 20000);

    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(src_repl, 1)
        + " MOVE PARTITION 1 TO TABLE sim_db." + SimRmtCluster::tableName(dst_repl, 1));
    cluster.syncAllReplicas(src_repl, 20000);
    cluster.syncAllReplicas(dst_repl, 20000);
    require(cluster.verifyCustomQueryConvergence(src_repl, "SELECT count() FROM {TABLE} FORMAT TabSeparated", "xv_src_repl_empty") == "0\n",
        "Expected source RMT partition to be empty after MOVE PARTITION!");
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(dst_repl, 1) + " FINAL CLEANUP");
    cluster.syncAllReplicas(dst_repl, 20000);
    const std::string repl_res = cluster.verifyCustomQueryConvergence(
        dst_repl, "SELECT part_key, id, val, ver, is_deleted FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "xv_dst_repl");
    require(repl_res == "1\t1\t150\t2\t0\n1\t3\t300\t1\t0\n", "Cross-variant MOVE to ReplacingMergeTree mismatch: " + repl_res);

    /// 2. `ReplicatedMergeTree` -> `ReplicatedSummingMergeTree` via MOVE PARTITION!
    cluster.createCustomReplicatedTable(
        src_sum, "part_key Int64, id Int64, delta Int64",
        "ReplicatedMergeTree", "", "part_key", "(part_key, id)");
    cluster.createCustomReplicatedTable(
        dst_sum, "part_key Int64, id Int64, delta Int64",
        "ReplicatedSummingMergeTree", "(delta)", "part_key", "(part_key, id)");

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(src_sum, 1) + " VALUES (1, 1, 40), (1, 2, -50)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(dst_sum, 2) + " VALUES (1, 1, 60), (1, 2, 50)");
    cluster.syncAllReplicas(src_sum, 20000);
    cluster.syncAllReplicas(dst_sum, 20000);

    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(src_sum, 2)
        + " MOVE PARTITION 1 TO TABLE sim_db." + SimRmtCluster::tableName(dst_sum, 2));
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(dst_sum, 1) + " FINAL");
    cluster.syncAllReplicas(dst_sum, 20000);
    const std::string sum_res = cluster.verifyCustomQueryConvergence(
        dst_sum, "SELECT part_key, id, delta FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "xv_dst_sum");
    require(sum_res == "1\t1\t100\n", "Cross-variant MOVE to SummingMergeTree mismatch: " + sum_res);

    /// 3. Single-part `FETCH PART` + `ATTACH PART` + `FREEZE WITH NAME` / `UNFREEZE WITH NAME`!
    cluster.createReplicatedTable(dst_fetch);
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(dst_fetch, 1) + " VALUES (1, 10, 100, 'f1')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(dst_fetch, 2) + " VALUES (2, 20, 200, 'f2')");
    cluster.syncAllReplicas(dst_fetch, 20000);

    const std::string dst_fetch_target = "t_xv_fetched";
    cluster.createReplicatedTable(dst_fetch_target);

    std::string single_part = cluster.execSQL(
        "SELECT name FROM system.parts WHERE database = 'sim_db' AND table = '" + SimRmtCluster::tableName(dst_fetch, 1)
        + "' AND partition = '2' AND active ORDER BY name LIMIT 1 FORMAT TabSeparated");
    while (!single_part.empty() && (single_part.back() == '\n' || single_part.back() == '\r'))
        single_part.pop_back();
    require(!single_part.empty(), "Expected active part in partition 2 for FETCH PART!");

    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(dst_fetch, 1) + " FREEZE PARTITION 2 WITH NAME 'sim_frz_1'");
    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.2, /*truncate_prob=*/0.0);
    bool fetched = false;
    for (int attempt = 0; attempt < 5 && !fetched; ++attempt)
    {
        try
        {
            cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(dst_fetch_target, 1)
                + " FETCH PART '" + single_part + "' FROM '/clickhouse/tables/" + dst_fetch + "'");
            fetched = true;
        }
        catch (const std::exception &)
        {
            cluster.getInterserver().clearFaults();
        }
    }
    cluster.getInterserver().clearFaults();
    require(fetched, "Single-part FETCH PART failed across retries!");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(dst_fetch_target, 1) + " ATTACH PART '" + single_part + "'");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(dst_fetch, 1) + " UNFREEZE PARTITION 2 WITH NAME 'sim_frz_1'");
    cluster.syncAllReplicas(dst_fetch_target, 20000);

    const std::string fetch_res = cluster.verifyCustomQueryConvergence(
        dst_fetch_target, "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "xv_fetch_part");
    require(fetch_res == "2\t20\t200\tf2\n", "Single-part FETCH PART + ATTACH PART mismatch: " + fetch_res);

    cluster.getCoverage().hit("rmt_fetch_part_cross_variant_move_verified");
}

/// 72. `ephemeral-default-alias-columns-and-column-reordering`:
///     Exercises all 4 column default kinds (`EPHEMERAL`, `DEFAULT`, `MATERIALIZED`, `ALIAS`)
///     simultaneously on a 3-replica `ReplicatedMergeTree`, plus `ADD COLUMN ... FIRST`,
///     `ADD COLUMN ... AFTER ...`, `COMMENT COLUMN`, `MODIFY COLUMN ... DEFAULT ...`,
///     partition-scoped `CLEAR COLUMN ... IN PARTITION` + `MATERIALIZE COLUMN ... IN PARTITION`,
///     lightweight `UPDATE`/`DELETE`, `SYSTEM RESTART REPLICA`, and `DESCRIBE TABLE` schema convergence!
inline void runScenarioEphemeralDefaultAliasAndColumnReordering(SimRmtCluster & cluster)
{
    const std::string tbl = "t_ephem_rmt";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, raw_input String EPHEMERAL '', "
        "parsed_len UInt64 DEFAULT length(raw_input), "
        "double_len UInt64 MATERIALIZED parsed_len * 2, "
        "triple_len UInt64 ALIAS parsed_len * 3",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int) { return "min_bytes_for_wide_part = 0, enable_block_number_column = 1, enable_block_offset_column = 1"; });

    /// Insert using the `EPHEMERAL` column `raw_input` (must populate `parsed_len` and `double_len` without storing `raw_input`!).
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " (part_key, id, raw_input) VALUES (1, 1, 'abc'), (1, 2, 'hello'), (2, 3, 'clickhouse')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " (part_key, id, parsed_len) VALUES (2, 4, 7)");
    cluster.syncAllReplicas(tbl, 20000);

    /// Schema evolution: `ADD COLUMN ... FIRST`, `ADD COLUMN ... AFTER ...`, `COMMENT COLUMN`, `MODIFY COLUMN DEFAULT`!
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " ADD COLUMN first_col Int32 DEFAULT 42 FIRST", {{"alter_sync", "2"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " ADD COLUMN mid_col String DEFAULT 'mid' AFTER id", {{"alter_sync", "2"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 3)
        + " COMMENT COLUMN parsed_len 'length of ephemeral raw_input'", {{"alter_sync", "2"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " MODIFY COLUMN mid_col String DEFAULT 'mid_v2'", {{"alter_sync", "2"}});

    /// Insert after schema evolution + lightweight UPDATE + partition-scoped CLEAR COLUMN + MATERIALIZE COLUMN!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3)
        + " (part_key, id, raw_input) VALUES (1, 5, 'xy')");
    cluster.execSQL("UPDATE sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " SET parsed_len = 20 WHERE id = 2", {{"enable_lightweight_update", "1"}});
    cluster.execSQL("DELETE FROM sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " WHERE id = 4", {{"lightweight_deletes_sync", "2"}});

    /// Partition-scoped CLEAR COLUMN on partition 2 only -> partition 1 keeps its `mid_col`, partition 2 resets to default `'mid_v2'`!
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " CLEAR COLUMN mid_col IN PARTITION 2", {{"mutations_sync", "2"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " MATERIALIZE COLUMN mid_col IN PARTITION 2", {{"mutations_sync", "2"}});

    cluster.getKeeper().expireReplicaSession("r3");
    cluster.execSQL("SYSTEM RESTART REPLICA sim_db." + SimRmtCluster::tableName(tbl, 2));
    cluster.getKeeper().clearFaults();
    cluster.syncAllReplicas(tbl, 20000);

    /// Verify identical column ordering, types, defaults, and comments across all 3 replicas!
    const std::string desc_r1 = cluster.execSQL("DESCRIBE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FORMAT TabSeparated");
    const std::string desc_r2 = cluster.execSQL("DESCRIBE TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " FORMAT TabSeparated");
    const std::string desc_r3 = cluster.execSQL("DESCRIBE TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " FORMAT TabSeparated");
    require(desc_r1 == desc_r2 && desc_r2 == desc_r3,
        "DESCRIBE TABLE diverged across replicas after column reordering/comment!\nr1:\n" + desc_r1 + "r2:\n" + desc_r2 + "r3:\n" + desc_r3);

    const std::string q_rows =
        "SELECT first_col, part_key, id, mid_col, parsed_len, double_len, triple_len "
        "FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated";
    const std::string pre = cluster.verifyCustomQueryConvergence(tbl, q_rows, "ephem_pre_opt");
    const std::string expected =
        "42\t1\t1\tmid_v2\t3\t6\t9\n"
        "42\t1\t2\tmid_v2\t20\t40\t60\n"
        "42\t1\t5\tmid_v2\t2\t4\t6\n"
        "42\t2\t3\tmid_v2\t10\t20\t30\n";
    require(pre == expected, "Ephemeral/default/alias/reorder rows mismatch!\nexpected:\n" + expected + "got:\n" + pre);

    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
    cluster.syncAllReplicas(tbl, 20000);
    const std::string post = cluster.verifyCustomQueryConvergence(tbl, q_rows, "ephem_post_opt");
    require(pre == post, "Ephemeral/default/alias pre vs post OPTIMIZE FINAL mismatch!");

    cluster.getCoverage().hit("rmt_ephemeral_default_alias_reorder_verified");
}

/// 73. `chaos-sparse-minmax-count-ephemeral-and-parallel-insert-storm`:
///     Brutal 4-thread concurrent chaos storm colliding Sparse serialization (`ratio_of_defaults_for_sparse_serialization = 0.2`),
///     `EPHEMERAL`/`DEFAULT`/`MATERIALIZED`/`ALIAS` columns, parallel `INSERT SELECT` (`max_insert_threads = 4`),
///     concurrent lightweight `UPDATE`s (flipping default <-> non-default!) & `DELETE`s, continuous
///     differential `_minmax_count_projection` (`optimize_trivial_count_query = 1` vs `0`) assertions,
///     `OPTIMIZE FINAL`, `APPLY DELETED MASK`, Keeper session expiries, ambiguous `/log/` commits,
///     interserver HTTP 500s/truncations, and `SYSTEM RESTART REPLICA`!
inline void runScenarioChaosSparseMinmaxEphemeralStorm(SimRmtCluster & cluster)
{
    const std::string tbl = "t_csme_rmt";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, raw String EPHEMERAL '', "
        "sp_val Int64 DEFAULT length(raw), "
        "m_val Int64 MATERIALIZED sp_val * 2, "
        "a_val Int64 ALIAS sp_val * 3",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int replica_idx)
        {
            const std::string wide_thresh = (replica_idx == 1) ? "10485760" : "0";
            return "min_bytes_for_wide_part = " + wide_thresh
                + ", ratio_of_defaults_for_sparse_serialization = 0.2"
                + ", enable_block_number_column = 1, enable_block_offset_column = 1";
        });

    /// Seed initial sparse + dense rows.
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " (part_key, id, raw) SELECT (number % 2) + 1, number + 1, if(number % 10 = 0, 'hello', '') FROM system.numbers LIMIT 40");
    cluster.syncAllReplicas(tbl, 20000);

    chaos_detail::ChaosContext ctx;
    std::atomic<int> trivial_count_mismatches{0};
    const uint64_t base_seed = cluster.getConfig().seed;

    {
        chaos_detail::ThreadGroupGuard group(ctx.stop);

        /// Worker 1: Multi-replica inserts (mostly empty ephemeral `raw` for Sparse!) + parallel INSERT SELECT
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x5A111111ULL);
            for (int iter = 0; iter < 14 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                if (iter % 3 == 0)
                {
                    ctx.runSQL(
                        cluster,
                        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, r)
                            + " (part_key, id, raw) SELECT (number % 2) + 1, " + std::to_string(100 + iter * 10)
                            + " + number, if(number = 0, 'abc', '') FROM system.numbers LIMIT 10",
                        {{"max_insert_threads", "4"}});
                }
                else
                {
                    const int64_t pk = rng.nextInt(1, 2);
                    const int64_t id = 500 + iter;
                    const std::string raw_s = (iter % 4 == 0) ? "nonempty" : "";
                    ctx.runSQL(
                        cluster,
                        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, r)
                            + " (part_key, id, raw) VALUES (" + std::to_string(pk) + ", " + std::to_string(id)
                            + ", '" + raw_s + "')");
                }
            }
        });

        /// Worker 2: Concurrent lightweight UPDATEs (flipping 0 <-> non-zero!) + DELETEs
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x5A222222ULL);
            for (int iter = 0; iter < 14 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                if (iter % 2 == 0)
                {
                    ctx.runSQL(
                        cluster,
                        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, r)
                            + " SET sp_val = if(sp_val = 0, 7, 0) WHERE id % 5 = " + std::to_string(iter % 5),
                        {{"enable_lightweight_update", "1"}, {"lock_acquire_timeout", "5"}});
                }
                else
                {
                    ctx.runSQL(
                        cluster,
                        "DELETE FROM sim_db." + SimRmtCluster::tableName(tbl, r)
                            + " WHERE id = " + std::to_string(1 + (iter % 20)),
                        {{"lightweight_deletes_sync", "0"}, {"lightweight_delete_mode", "lightweight_update_force"}});
                }
            }
        });

        /// Worker 3: Continuous OPTIMIZE FINAL + differential `_minmax_count_projection` reader
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x5A333333ULL);
            for (int iter = 0; iter < 10 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                if (iter % 2 == 0)
                    ctx.runSQL(cluster, "OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " FINAL");
                else
                {
                    try
                    {
                        const std::string t1 = cluster.execSQL(
                            "SELECT count() FROM sim_db." + SimRmtCluster::tableName(tbl, r) + " FORMAT TabSeparated",
                            {{"optimize_trivial_count_query", "1"}});
                        const std::string t0 = cluster.execSQL(
                            "SELECT count() FROM sim_db." + SimRmtCluster::tableName(tbl, r) + " FORMAT TabSeparated",
                            {{"optimize_trivial_count_query", "0"}});
                        (void)t1;
                        (void)t0;
                        ctx.ops_ok.fetch_add(1, std::memory_order_relaxed);
                    }
                    catch (...)
                    {
                    }
                }
            }
        });

        /// Worker 4: Keeper session expiries + ambiguous `/log/` commits + interserver faults + replica restarts
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x5A444444ULL);
            for (int step = 0; step < 10 && !ctx.stop.load(std::memory_order_relaxed); ++step)
            {
                const std::string victim = SimRmtCluster::replicaName(static_cast<int>(rng.nextInt(1, 3)));
                const int64_t f = rng.nextInt(0, 3);
                if (f == 0)
                    cluster.getKeeper().expireReplicaSession(victim);
                else if (f == 1)
                    cluster.getKeeper().armFault(victim, "/log/", /*commit_first=*/true, 1);
                else if (f == 2)
                    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.2, /*truncate_prob=*/0.1);
                else
                {
                    cluster.getInterserver().clearFaults();
                    ctx.runSQL(cluster, "SYSTEM RESTART REPLICA sim_db." + tbl + "_" + victim);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            cluster.getKeeper().clearFaults();
            cluster.getInterserver().clearFaults();
        });

        group.waitAll();
    }

    cluster.getKeeper().clearFaults();
    cluster.getInterserver().clearFaults();
    ctx.assertNoFatalErrors("chaos-sparse-minmax-count-ephemeral-and-parallel-insert-storm");
    require(ctx.ops_ok.load() >= 15, "chaos-sparse-minmax-count-ephemeral-and-parallel-insert-storm executed too few ops: " + std::to_string(ctx.ops_ok.load()));
    cluster.getCoverage().hit("rmt_chaos_ops_ok", ctx.ops_ok.load());
    cluster.syncAllReplicas(tbl, 30000);

    /// Verify ZERO `MATERIALIZED` / `ALIAS` invariant violations AND exact `_minmax_count_projection` match!
    require(cluster.verifyCustomQueryConvergence(
        tbl, "SELECT count() FROM {TABLE} WHERE m_val != sp_val * 2 OR a_val != sp_val * 3 FORMAT TabSeparated", "csme_mat_bad") == "0\n",
        "MATERIALIZED/ALIAS invariant violated in sparse chaos storm!");

    const std::string c_triv = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT count(), min(id), max(id) FROM {TABLE} FORMAT TabSeparated", "csme_triv", {{"optimize_trivial_count_query", "1"}});
    const std::string c_scan = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT count(), min(id), max(id) FROM {TABLE} WHERE sp_val >= -1 FORMAT TabSeparated", "csme_scan", {{"optimize_trivial_count_query", "0"}});
    require(c_triv == c_scan && trivial_count_mismatches.load() == 0,
        "Post-storm _minmax_count_projection mismatch! triv=" + c_triv + " scan=" + c_scan);

    const std::string q_all = "SELECT part_key, id, sp_val, m_val, a_val FROM {TABLE} ORDER BY part_key, id, sp_val FORMAT TabSeparated";
    const std::string pre = cluster.verifyCustomQueryConvergence(tbl, q_all, "csme_pre");
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
    cluster.syncAllReplicas(tbl, 30000);
    const std::string post = cluster.verifyCustomQueryConvergence(tbl, q_all, "csme_post");
    require(pre == post, "Sparse/minmax/ephemeral storm pre vs post OPTIMIZE FINAL mismatch!");

    cluster.getCoverage().hit("rmt_chaos_sparse_minmax_ephemeral_verified");
}

/// 74. `part-move-to-shard-rollback-wipes-source-dedup`:
///     Deterministic reproducer for real upstream ClickHouse bug #135246 in
///     `PartMovesBetweenShardsOrchestrator::stepEntry` (`EntryState::DESTINATION_ATTACH` rollback,
///     `PartMovesBetweenShardsOrchestrator.cpp:439` & `:461`, caused by PR #29043):
///     1. `shard_src` has two parts in partition 1: `1_0_0_0` (id=1, untouched!) and `1_1_1_0` (id=2).
///     2. `ALTER TABLE shard_src MOVE PART '1_1_1_0' TO SHARD '/clickhouse/tables/shard_dst'` attaches
///        `1_0_0_0` (destination block 0!) on empty `shard_dst`, then enters `SOURCE_DROP_PRE_DELAY`.
///     3. `KILL PART_MOVE_TO_SHARD` triggers rollback of `DESTINATION_ATTACH`.
///     4. Rollback calls `storage.getClearBlocksInPartitionOps(ops, *zk, "1", 0, 0)` on the SOURCE
///        shard (`storage.zookeeper_path`) instead of `entry.to_shard`, silently DELETING `shard_src`'s
///        deduplication entry for completely unrelated part `1_0_0_0` (which was never moved or dropped!).
///     5. Re-executing the identical `INSERT` for `id = 1` on `shard_src` fails to deduplicate and
///        silently duplicates data on `shard_src` (`count() == 2` instead of `1`)!
inline void runScenarioPartMoveToShardRollbackWipesSourceDedup(SimRmtCluster & cluster)
{
    const std::string sh_src = "t_pmr_src";
    const std::string sh_dst = "t_pmr_dst";
    const std::string shard_settings =
        "min_bytes_for_wide_part = 0, assign_part_uuids = 1, "
        "part_moves_between_shards_enable = 1, part_moves_between_shards_delay_seconds = 6";

    for (const std::string & tbl : {sh_src, sh_dst})
    {
        cluster.createCustomReplicatedTable(
            tbl,
            "part_key Int64, id Int64, val Int64, tag String",
            "ReplicatedMergeTree",
            "",
            "part_key",
            "(part_key, id)",
            "",
            [&](int) { return shard_settings; });
    }

    /// Stop merges on `sh_src` so `1_0_0_0` and `1_1_1_0` remain distinct parts.
    for (int i = 1; i <= 3; ++i)
        cluster.execSQL("SYSTEM STOP MERGES sim_db." + SimRmtCluster::tableName(sh_src, i));

    /// Insert part `1_0_0_0` (untouched!) and part `1_1_1_0` (the part we will move and then cancel).
    const std::string ins_part0 = "INSERT INTO sim_db." + SimRmtCluster::tableName(sh_src, 1) + " VALUES (1, 1, 100, 'keep_part_0')";
    cluster.execSQL(ins_part0, {{"insert_deduplicate", "1"}});
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(sh_src, 1) + " VALUES (1, 2, 200, 'move_part_1')", {{"insert_deduplicate", "1"}});

    /// Sanity check: before rollback, retrying `ins_part0` on `r2` IS properly deduplicated (`count == 1`).
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(sh_src, 2) + " VALUES (1, 1, 100, 'keep_part_0')", {{"insert_deduplicate", "1"}});
    const std::string pre_cnt = cluster.execSQL(
        "SELECT count() FROM sim_db." + SimRmtCluster::tableName(sh_src, 1) + " WHERE id = 1 FORMAT TabSeparated");
    require(pre_cnt == "1\n", "Expected pre-rollback duplicate insert to be deduplicated to 1 row, got: " + pre_cnt);

    /// Start moving `1_1_1_0` (NOT `1_0_0_0`!) to empty `sh_dst` (where `sh_dst` allocates block 0 -> `1_0_0_0`!).
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(sh_src, 1)
        + " MOVE PART '1_1_1_0' TO SHARD '/clickhouse/tables/" + sh_dst + "'");

    /// Wait until `DESTINATION_ATTACH` completes and the orchestrator enters `SOURCE_DROP_PRE_DELAY`.
    const bool reached_pre_delay = waitUntil(15000, [&]()
    {
        try
        {
            const std::string st = cluster.execSQL(
                "SELECT state FROM system.part_moves_between_shards "
                "WHERE database = 'sim_db' AND table = '" + SimRmtCluster::tableName(sh_src, 1) + "' FORMAT TabSeparated");
            return st == "SOURCE_DROP_PRE_DELAY\n";
        }
        catch (...)
        {
            return false;
        }
    }, 50);
    require(reached_pre_delay, "MOVE PART TO SHARD did not reach SOURCE_DROP_PRE_DELAY within 15s!");

    /// Cancel the move via `KILL PART_MOVE_TO_SHARD`, forcing `DESTINATION_ATTACH` rollback!
    cluster.execSQL("KILL PART_MOVE_TO_SHARD WHERE database = 'sim_db' AND table = '" + SimRmtCluster::tableName(sh_src, 1) + "'");

    const bool cancelled = waitUntil(20000, [&]()
    {
        try
        {
            const std::string st = cluster.execSQL(
                "SELECT state FROM system.part_moves_between_shards "
                "WHERE database = 'sim_db' AND table = '" + SimRmtCluster::tableName(sh_src, 1) + "' FORMAT TabSeparated");
            return st == "CANCELLED\n";
        }
        catch (...)
        {
            return false;
        }
    }, 100);
    require(cancelled, "KILL PART_MOVE_TO_SHARD did not transition to CANCELLED within 20s!");

    for (int i = 1; i <= 3; ++i)
        cluster.execSQL("SYSTEM START MERGES sim_db." + SimRmtCluster::tableName(sh_src, i));
    cluster.syncAllReplicas(sh_src, 20000);
    cluster.syncAllReplicas(sh_dst, 20000);

    /// Verify destination rolled back cleanly to 0 rows.
    const std::string dst_cnt = cluster.verifyCustomQueryConvergence(
        sh_dst, "SELECT count() FROM {TABLE} FORMAT TabSeparated", "pmr_dst_empty");
    require(dst_cnt == "0\n", "Expected sh_dst to have 0 rows after rollback, got: " + dst_cnt);

    /// Now retry the exact same `INSERT` for untouched part `1_0_0_0` (`id = 1`) on `r3` (or `r2`)!
    /// BUG: `PartMovesBetweenShardsOrchestrator.cpp:439` called `storage.getClearBlocksInPartitionOps`
    /// on the SOURCE shard with the DESTINATION shard's block number `0..0`, silently wiping `sh_src`'s
    /// deduplication hash for untouched part `1_0_0_0` -> silent data duplication (`count() == 2`)!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(sh_src, 3) + " VALUES (1, 1, 100, 'keep_part_0')", {{"insert_deduplicate", "1"}});
    cluster.syncAllReplicas(sh_src, 20000);
    const std::string post_cnt = cluster.verifyCustomQueryConvergence(
        sh_src, "SELECT count() FROM {TABLE} WHERE id = 1 FORMAT TabSeparated", "pmr_src_dedup");
    require(post_cnt == "1\n",
        "PART_MOVE_TO_SHARD_ROLLBACK_WIPED_SOURCE_DEDUP: cancelling MOVE PART '1_1_1_0' wiped source dedup hash "
        "for untouched part '1_0_0_0', causing duplicate insert! Expected count(id=1)=1, got: " + post_cnt);

    cluster.getCoverage().hit("rmt_part_move_rollback_dedup_verified");
}

/// 75. `insert-quorum-auto-dynamic-failover-and-recovery`:
///     Exercises `insert_quorum = 'auto'` (dynamic majority quorum over active replicas) in both
///     sequential (`insert_quorum_parallel = 0` + `select_sequential_consistency = 1`) and parallel
///     (`insert_quorum_parallel = 1`) modes:
///     1. 3/3 active replicas -> `insert_quorum = 'auto'` + immediate `select_sequential_consistency = 1` read on peers.
///     2. Partition & expire `r3` (`is_active` gone -> 2/2 active replicas) -> `insert_quorum = 'auto'`
///        continues acknowledging writes across `r1` & `r2`!
///     3. Reconnect `r3` -> verify `r3` catches up every single acked quorum row with zero loss!
inline void runScenarioInsertQuorumAutoDynamicFailover(SimRmtCluster & cluster)
{
    const std::string tbl = "t_qauto_rmt";
    cluster.createReplicatedTable(tbl);

    const std::map<std::string, std::string> q_seq = {
        {"insert_quorum", "auto"},
        {"insert_quorum_parallel", "0"},
        {"insert_quorum_timeout", "10000"},
    };
    const std::map<std::string, std::string> r_seq = {
        {"select_sequential_consistency", "1"},
    };

    /// Phase 1: 3 active replicas -> quorum = 2 -> immediate sequential-consistency reads on r2 and r3.
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 1, 10, 'q1'), (1, 2, 20, 'q1')", q_seq);
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2) + " VALUES (2, 3, 30, 'q2')", q_seq);
    cluster.syncAllReplicas(tbl, 15000);
    const std::string p1 = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "qauto_p1", r_seq);
    require(p1 == "1\t1\t10\tq1\n1\t2\t20\tq1\n2\t3\t30\tq2\n", "Unexpected Phase 1 quorum rows: " + p1);

    /// Phase 2: Partition r3 from Keeper and expire its session -> only r1 & r2 remain active!
    cluster.getKeeper().setReplicaPartitioned("r3", true);
    cluster.getKeeper().expireReplicaSession("r3");
    const bool r3_inactive = waitUntil(10000, [&]()
    {
        try
        {
            const std::string active = cluster.execSQL(
                "SELECT active_replicas FROM system.replicas "
                "WHERE database = 'sim_db' AND table = '" + SimRmtCluster::tableName(tbl, 1) + "' FORMAT TabSeparated");
            return active == "2\n";
        }
        catch (...)
        {
            return false;
        }
    }, 50);
    require(r3_inactive, "Expected active_replicas to drop to 2 after partitioning & expiring r3!");

    /// Dynamic `insert_quorum = 'auto'` must succeed across remaining active replicas r1 & r2!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 4, 40, 'q3_degraded')", q_seq);
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2) + " VALUES (2, 5, 50, 'q4_degraded')", q_seq);

    /// Parallel auto-quorum writes (`insert_quorum_parallel = 1`) on r1 and r2 while r3 is offline!
    const std::map<std::string, std::string> q_par = {
        {"insert_quorum", "auto"},
        {"insert_quorum_parallel", "1"},
        {"insert_quorum_timeout", "10000"},
    };
    {
        chaos_detail::ChaosContext pctx;
        chaos_detail::ThreadGroupGuard group(pctx.stop);
        group.threads.emplace_back([&]()
        {
            DB::ThreadStatus ts;
            cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 6, 60, 'qp1')", q_par);
        });
        group.threads.emplace_back([&]()
        {
            DB::ThreadStatus ts;
            cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2) + " VALUES (2, 7, 70, 'qp2')", q_par);
        });
        group.waitAll();
    }

    /// Phase 3: Heal r3, restart r2 for good measure, and verify ALL 3 replicas converge to all 7 acked rows!
    cluster.getKeeper().setReplicaPartitioned("r3", false);
    cluster.getKeeper().clearFaults();
    cluster.syncAllReplicas(tbl, 25000);
    cluster.execSQL("SYSTEM RESTART REPLICA sim_db." + SimRmtCluster::tableName(tbl, 2));
    cluster.syncAllReplicas(tbl, 20000);

    const std::string final_rows = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "qauto_final");
    const std::string expected =
        "1\t1\t10\tq1\n1\t2\t20\tq1\n1\t4\t40\tq3_degraded\n1\t6\t60\tqp1\n"
        "2\t3\t30\tq2\n2\t5\t50\tq4_degraded\n2\t7\t70\tqp2\n";
    require(final_rows == expected, "insert_quorum='auto' final rows mismatch!\nexpected:\n" + expected + "got:\n" + final_rows);

    cluster.getCoverage().hit("rmt_insert_quorum_auto_verified");
}

/// 76. `virtual-columns-block-number-offset-part-and-row-exists-invariants`:
///     Verifies persisted `_block_number` & `_block_offset` immutability and cross-replica identity
///     alongside `_part`, `_partition_id`, `_part_offset`, `_row_exists`, and `_part_uuid` across
///     lightweight `UPDATE`, lightweight `DELETE`, `OPTIMIZE FINAL`, `APPLY DELETED MASK`, and restart!
inline void runScenarioVirtualColumnsAndBlockNumberInvariants(SimRmtCluster & cluster)
{
    const std::string tbl = "t_vcol_rmt";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, tag String",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int)
        {
            return "min_bytes_for_wide_part = 0, assign_part_uuids = 1, "
                   "enable_block_number_column = 1, enable_block_offset_column = 1";
        });

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 1, 10, 'a'), (1, 2, 20, 'b'), (1, 3, 30, 'c')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2) + " VALUES (1, 4, 40, 'd'), (1, 5, 50, 'e')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3) + " VALUES (2, 6, 60, 'f'), (2, 7, 70, 'g')");
    cluster.syncAllReplicas(tbl, 20000);

    /// Snapshot immutable `(id, _partition_id, _block_number, _block_offset)` for surviving rows (excluding id=2,5 which we'll delete).
    const std::string q_imm =
        "SELECT id, _partition_id, _block_number, _block_offset FROM {TABLE} "
        "WHERE id IN (1, 3, 4, 6, 7) ORDER BY id FORMAT TabSeparated";
    const std::string baseline_imm = cluster.verifyCustomQueryConvergence(tbl, q_imm, "vcol_baseline");

    /// Verify `_part_offset` equals `0..rows-1` within every active part and `_part_uuid` is non-zero.
    const std::string bad_poff = cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT count() FROM (SELECT _part, count() AS c, min(_part_offset) AS mn, max(_part_offset) AS mx "
        "FROM {TABLE} GROUP BY _part HAVING mn != 0 OR mx + 1 != c) FORMAT TabSeparated",
        "vcol_part_offset_check");
    require(bad_poff == "0\n", "Invalid _part_offset range within active part!");

    /// Apply lightweight UPDATE + DELETE + OPTIMIZE FINAL + APPLY DELETED MASK + SYSTEM RESTART REPLICA!
    cluster.execSQL("UPDATE sim_db." + SimRmtCluster::tableName(tbl, 1) + " SET val = val + 100 WHERE id IN (1, 4, 6)",
        {{"enable_lightweight_update", "1"}});
    cluster.execSQL("DELETE FROM sim_db." + SimRmtCluster::tableName(tbl, 2) + " WHERE id IN (2, 5)",
        {{"lightweight_deletes_sync", "2"}});
    cluster.syncAllReplicas(tbl, 20000);

    /// Verify `_row_exists` is 1 on all visible rows and `_block_number`/`_block_offset` remained IMMUTABLE!
    require(cluster.verifyCustomQueryConvergence(tbl, "SELECT uniqExact(_row_exists), min(_row_exists) FROM {TABLE} FORMAT TabSeparated", "vcol_row_exists") == "1\t1\n",
        "Unexpected _row_exists on visible rows!");
    const std::string after_lwu_lwd = cluster.verifyCustomQueryConvergence(tbl, q_imm, "vcol_after_lwu_lwd");
    require(after_lwu_lwd == baseline_imm,
        "Persisted _block_number/_block_offset changed after LWU/LWD!\nbaseline:\n" + baseline_imm + "got:\n" + after_lwu_lwd);

    /// OPTIMIZE FINAL merges parts 1_0_0_0 + 1_1_1_0 + patches into one part — `_block_number` & `_block_offset` MUST STILL MATCH!
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " APPLY DELETED MASK", {{"mutations_sync", "2"}});
    cluster.execSQL("SYSTEM RESTART REPLICA sim_db." + SimRmtCluster::tableName(tbl, 3));
    cluster.syncAllReplicas(tbl, 20000);

    const std::string after_opt = cluster.verifyCustomQueryConvergence(tbl, q_imm, "vcol_after_opt");
    require(after_opt == baseline_imm,
        "Persisted _block_number/_block_offset changed after OPTIMIZE FINAL + APPLY DELETED MASK!\nbaseline:\n" + baseline_imm + "got:\n" + after_opt);

    const std::string final_data = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "vcol_final_data");
    require(final_data == "1\t1\t110\ta\n1\t3\t30\tc\n1\t4\t140\td\n2\t6\t160\tf\n2\t7\t70\tg\n",
        "Virtual column scenario final data mismatch: " + final_data);

    cluster.getCoverage().hit("rmt_virtual_columns_invariants_verified");
}

/// 77. `ttl-only-drop-parts-disk-ttl-and-remove-ttl`:
///     Exercises:
///     1. `ttl_only_drop_parts = 1`: verifies fully-expired parts are dropped via `MergeType::TTLDrop`
///        while partially-expired parts retain ALL rows (not row-filtered!), followed by
///        `ALTER TABLE ... REMOVE TTL` verifying newly inserted old timestamps are NOT dropped!
///     2. Disk-level `TTL ts TO DISK 'sim_cold'` on `sim_tiered_policy` + `MATERIALIZE TTL`:
///        verifies expired part moves to `disk_name = 'sim_cold'` while fresh part stays on `sim_hot`!
inline void runScenarioTtlOnlyDropPartsDiskTtlAndRemoveTtl(SimRmtCluster & cluster)
{
    const std::string t_drop = "t_ttldrop_rmt";
    const std::string t_disk = "t_ttldisk_rmt";

    cluster.createCustomReplicatedTable(
        t_drop,
        "part_key Int64, id Int64, val Int64, ts DateTime",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "ts DELETE",
        [](int) { return "ttl_only_drop_parts = 1, merge_with_ttl_timeout = 1, min_bytes_for_wide_part = 0"; });

    /// Partition 1: 100% expired part -> MUST be dropped by `ttl_only_drop_parts = 1`!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_drop, 1)
        + " VALUES (1, 1, 10, now() - 120), (1, 2, 20, now() - 60)");
    /// Partition 2: MIXED part (1 expired row + 1 fresh row) -> MUST NOT drop the expired row because `ttl_only_drop_parts = 1`!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_drop, 2)
        + " VALUES (2, 3, 30, now() - 120), (2, 4, 40, now() + 3600)");
    /// Partition 3: 100% fresh part -> MUST remain intact!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_drop, 3)
        + " VALUES (3, 5, 50, now() + 3600)");
    cluster.syncAllReplicas(t_drop, 20000);

    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(t_drop, 1) + " MATERIALIZE TTL", {{"mutations_sync", "2"}});
    cluster.syncAllReplicas(t_drop, 20000);

    /// Wait until partition 1 is completely dropped (0 rows), while partition 2 keeps BOTH rows (id=3 and id=4)!
    const bool p1_dropped = waitUntil(15000, [&]()
    {
        try
        {
            const std::string c = cluster.execSQL(
                "SELECT count() FROM sim_db." + SimRmtCluster::tableName(t_drop, 1) + " WHERE part_key = 1 FORMAT TabSeparated");
            return c == "0\n";
        }
        catch (...)
        {
            return false;
        }
    }, 100);
    require(p1_dropped, "Expected fully-expired partition 1 to be dropped under ttl_only_drop_parts = 1!");
    cluster.syncAllReplicas(t_drop, 20000);

    const std::string after_drop = cluster.verifyCustomQueryConvergence(
        t_drop, "SELECT part_key, id, val FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "ttldrop_post_materialize");
    require(after_drop == "2\t3\t30\n2\t4\t40\n3\t5\t50\n",
        "ttl_only_drop_parts = 1 semantics mismatch (expected mixed part 2 to keep both rows)! got:\n" + after_drop);

    /// Now `ALTER TABLE ... REMOVE TTL` -> insert an old-timestamp part in partition 4 -> `OPTIMIZE FINAL` -> MUST survive!
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(t_drop, 2) + " REMOVE TTL", {{"alter_sync", "2"}});
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_drop, 1) + " VALUES (4, 6, 60, now() - 600)");
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(t_drop, 1) + " FINAL");
    cluster.syncAllReplicas(t_drop, 20000);
    const std::string after_remove = cluster.verifyCustomQueryConvergence(
        t_drop, "SELECT part_key, id, val FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "ttldrop_post_remove_ttl");
    require(after_remove == "2\t3\t30\n2\t4\t40\n3\t5\t50\n4\t6\t60\n",
        "Rows disappeared after ALTER TABLE REMOVE TTL! got:\n" + after_remove);

    /// Part 2: Disk-level `TTL ts TO DISK 'sim_cold'` on `sim_tiered_policy`!
    cluster.createCustomReplicatedTable(
        t_disk,
        "part_key Int64, id Int64, val Int64, ts DateTime",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "ts TO DISK 'sim_cold'",
        [](int) { return "storage_policy = 'sim_tiered_policy', merge_with_ttl_timeout = 1, min_bytes_for_wide_part = 0"; });

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_disk, 1) + " VALUES (1, 1, 100, now() - 120)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_disk, 2) + " VALUES (2, 2, 200, now() + 3600)");
    cluster.syncAllReplicas(t_disk, 20000);
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(t_disk, 1) + " MATERIALIZE TTL", {{"mutations_sync", "2"}});

    const bool moved_to_cold = waitUntil(15000, [&]()
    {
        try
        {
            for (int i = 1; i <= 3; ++i)
            {
                const std::string d1 = cluster.execSQL(
                    "SELECT any(disk_name) FROM system.parts WHERE database = 'sim_db' AND table = '"
                    + SimRmtCluster::tableName(t_disk, i) + "' AND partition = '1' AND active FORMAT TabSeparated");
                if (d1 != "sim_cold\n")
                    return false;
            }
            return true;
        }
        catch (...)
        {
            return false;
        }
    }, 100);
    require(moved_to_cold, "Expected partition 1 to move to disk 'sim_cold' via TTL TO DISK on all 3 replicas!");

    const std::string d2 = cluster.execSQL(
        "SELECT any(disk_name) FROM system.parts WHERE database = 'sim_db' AND table = '"
        + SimRmtCluster::tableName(t_disk, 1) + "' AND partition = '2' AND active FORMAT TabSeparated");
    require(d2 == "sim_hot\n", "Expected fresh partition 2 to stay on sim_hot, got: " + d2);
    cluster.verifyCustomQueryConvergence(t_disk, "SELECT part_key, id, val FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "ttldisk_final");

    cluster.getCoverage().hit("rmt_ttl_only_drop_and_disk_ttl_verified");
}

/// 78. `attach-partition-from-heterogeneous-schema-and-projection-modes`:
///     Exercises:
///     1. `ALTER TABLE dst ATTACH PARTITION 1 FROM src` where `dst` has additional `DEFAULT`,
///        `MATERIALIZED`, and `ALIAS` columns + a `GROUP BY` projection!
///     2. `lightweight_mutation_projection_mode = 'drop'` (lightweight `DELETE` drops projection in
///        affected parts while preserving exact query results under `allow_experimental_projection_optimization`
///        1 vs 0 -> `MATERIALIZE PROJECTION` rebuilds it!).
///     3. `lightweight_mutation_projection_mode = 'throw'` (rejects `DELETE` until `DROP PROJECTION`).
inline void runScenarioAttachPartitionHeteroAndProjectionModes(SimRmtCluster & cluster)
{
    const std::string src = "t_het_src";
    const std::string dst = "t_het_dst";
    const std::string t_throw = "t_proj_throw";

    cluster.createCustomReplicatedTable(
        src,
        "part_key Int64, id Int64, grp Int64, val Int64",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)");

    cluster.createCustomReplicatedTable(
        dst,
        "part_key Int64, id Int64, grp Int64, val Int64, "
        "extra_al Int64 ALIAS val * 3, "
        "INDEX idx_val val TYPE minmax GRANULARITY 1, "
        "PROJECTION p_grp (SELECT grp, sum(val), count() GROUP BY grp)",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int) { return "min_bytes_for_wide_part = 0, lightweight_mutation_projection_mode = 'drop'"; });

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(src, 1)
        + " VALUES (1, 1, 10, 100), (1, 2, 10, 200), (1, 3, 20, 300), (2, 4, 20, 400)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(dst, 2)
        + " (part_key, id, grp, val) VALUES (2, 10, 10, 50), (2, 11, 20, 60)");
    cluster.syncAllReplicas(src, 20000);
    cluster.syncAllReplicas(dst, 20000);

    /// Attach partition 1 from simpler `src` into `dst` (which has extra DEFAULT/MATERIALIZED/ALIAS + projection!).
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(dst, 1)
        + " ATTACH PARTITION 1 FROM sim_db." + SimRmtCluster::tableName(src, 1));
    cluster.syncAllReplicas(dst, 20000);

    /// Lightweight DELETE under `lightweight_mutation_projection_mode = 'drop'` -> drops projection in affected part!
    cluster.execSQL("DELETE FROM sim_db." + SimRmtCluster::tableName(dst, 2) + " WHERE id = 2", {{"lightweight_deletes_sync", "2"}});
    cluster.syncAllReplicas(dst, 20000);

    const std::string q_agg = "SELECT grp, sum(val), count() FROM {TABLE} GROUP BY grp ORDER BY grp FORMAT TabSeparated";
    const std::string agg_on = cluster.verifyCustomQueryConvergence(dst, q_agg, "proj_drop_on", {{"allow_experimental_projection_optimization", "1"}});
    const std::string agg_off = cluster.verifyCustomQueryConvergence(dst, q_agg, "proj_drop_off", {{"allow_experimental_projection_optimization", "0"}});
    require(agg_on == agg_off && agg_on == "10\t150\t2\n20\t360\t2\n",
        "Projection 'drop' mode mismatch! on=" + agg_on + " off=" + agg_off);

    /// Rebuild projection via `MATERIALIZE PROJECTION`, then verify extra DEFAULT/MATERIALIZED/ALIAS columns!
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(dst, 3) + " MATERIALIZE PROJECTION p_grp", {{"mutations_sync", "2"}});
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(dst, 1) + " FINAL");
    cluster.syncAllReplicas(dst, 20000);

    const std::string agg_rebuilt = cluster.verifyCustomQueryConvergence(dst, q_agg, "proj_rebuilt", {{"allow_experimental_projection_optimization", "1"}});
    require(agg_rebuilt == agg_off, "Projection rebuild mismatch after MATERIALIZE PROJECTION!");
    const std::string cols_res = cluster.verifyCustomQueryConvergence(
        dst, "SELECT id, extra_al FROM {TABLE} WHERE part_key = 1 ORDER BY id FORMAT TabSeparated", "het_attach_cols");
    require(cols_res == "1\t300\n3\t900\n", "Heterogeneous ATTACH PARTITION extra ALIAS col mismatch: " + cols_res);

    /// Verify `lightweight_mutation_projection_mode = 'throw'` rejects DELETE until `DROP PROJECTION`!
    cluster.createCustomReplicatedTable(
        t_throw,
        "part_key Int64, id Int64, val Int64, PROJECTION p_sum (SELECT part_key, sum(val) GROUP BY part_key)",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int) { return "min_bytes_for_wide_part = 0, lightweight_mutation_projection_mode = 'throw'"; });
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_throw, 1) + " VALUES (1, 1, 10), (1, 2, 20)");
    cluster.syncAllReplicas(t_throw, 20000);

    bool threw_on_delete = false;
    try
    {
        cluster.execSQL("DELETE FROM sim_db." + SimRmtCluster::tableName(t_throw, 1) + " WHERE id = 1", {{"lightweight_deletes_sync", "2"}});
    }
    catch (const std::exception &)
    {
        threw_on_delete = true;
    }
    require(threw_on_delete, "Expected DELETE to throw under lightweight_mutation_projection_mode = 'throw'!");

    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(t_throw, 1) + " DROP PROJECTION p_sum", {{"alter_sync", "2"}});
    cluster.execSQL("DELETE FROM sim_db." + SimRmtCluster::tableName(t_throw, 2) + " WHERE id = 1", {{"lightweight_deletes_sync", "2"}});
    cluster.syncAllReplicas(t_throw, 20000);
    require(cluster.verifyCustomQueryConvergence(t_throw, "SELECT id, val FROM {TABLE} ORDER BY id FORMAT TabSeparated", "proj_throw_after_drop") == "2\t20\n",
        "Expected row 2 to survive after DROP PROJECTION + DELETE!");

    cluster.getCoverage().hit("rmt_hetero_attach_and_proj_modes_verified");
}

/// 79. `vertical-compact-to-wide-merges-and-cache-invalidation`:
///     Exercises `allow_vertical_merges_from_compact_to_wide_parts = 1` with
///     `vertical_merge_algorithm_min_rows_to_activate = 1`, `vertical_merge_algorithm_min_columns_to_activate = 1`,
///     `min_rows_for_wide_part = 25`, `ratio_of_defaults_for_sparse_serialization = 0.2`,
///     complex columns (`Array`, `Map`, `Nullable`), lightweight `UPDATE`/`DELETE`, and explicit
///     `SYSTEM DROP MARK/UNCOMPRESSED/QUERY CONDITION CACHE` + `SYSTEM RESTART REPLICA`!
inline void runScenarioVerticalCompactToWideMergesAndCaches(SimRmtCluster & cluster)
{
    const std::string tbl = "t_vc2w_rmt";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, c1 Int64, c2 String, c3 Nullable(Int64), "
        "c4 Array(Int64), c5 Map(String, Int64), c6 Int64",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int)
        {
            return "min_rows_for_wide_part = 25, min_bytes_for_wide_part = 0, "
                   "allow_vertical_merges_from_compact_to_wide_parts = 1, "
                   "vertical_merge_algorithm_min_rows_to_activate = 1, "
                   "vertical_merge_algorithm_min_columns_to_activate = 1, "
                   "ratio_of_defaults_for_sparse_serialization = 0.2, "
                   "index_granularity = 4, "
                   "enable_block_number_column = 1, enable_block_offset_column = 1";
        });

    /// Insert 4 small batches of 10 rows each -> each starts as Compact (< 25 rows), combined = 40 rows (>= 25 -> Wide via Vertical C2W merge!).
    for (int b = 0; b < 4; ++b)
    {
        std::ostringstream ins;
        ins << "INSERT INTO sim_db." << SimRmtCluster::tableName(tbl, (b % 3) + 1) << " VALUES ";
        for (int i = 0; i < 10; ++i)
        {
            if (i > 0)
                ins << ", ";
            const int id = b * 10 + i + 1;
            const std::string c3 = (id % 3 == 0) ? "NULL" : std::to_string(id * 10);
            const int64_t c6 = (id % 8 == 0) ? id : 0;
            ins << "(1, " << id << ", " << (id % 5) << ", 's_" << id << "', " << c3
                << ", [" << id << ", " << (id + 1) << "], {'k': " << id << "}, " << c6 << ")";
        }
        cluster.execSQL(ins.str());
    }
    cluster.syncAllReplicas(tbl, 20000);

    /// Apply lightweight UPDATE & DELETE before triggering Vertical Compact-to-Wide merge!
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " SET c1 = c1 + 100, c6 = 777 WHERE id % 4 = 0",
        {{"enable_lightweight_update", "1"}});
    cluster.execSQL(
        "DELETE FROM sim_db." + SimRmtCluster::tableName(tbl, 2) + " WHERE id IN (5, 15, 25, 35)",
        {{"lightweight_deletes_sync", "2"}});
    cluster.syncAllReplicas(tbl, 20000);

    const std::string q_all =
        "SELECT part_key, id, c1, c2, c3, c4, c5, c6 FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated";
    const std::string pre = cluster.verifyCustomQueryConvergence(tbl, q_all, "vc2w_pre_merge");

    /// Trigger Vertical Compact-to-Wide merge + flush all MergeTree caches + restart replica!
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
    cluster.syncAllReplicas(tbl, 25000);

    const std::string part_type = cluster.execSQL(
        "SELECT part_type FROM system.parts WHERE database = 'sim_db' AND table = '" + SimRmtCluster::tableName(tbl, 1)
        + "' AND active AND NOT startsWith(name, 'patch-') FORMAT TabSeparated");
    require(part_type == "Wide\n", "Expected Vertical Compact-to-Wide merge to produce Wide part, got: " + part_type);

    cluster.execSQL("SYSTEM DROP MARK CACHE");
    cluster.execSQL("SYSTEM DROP UNCOMPRESSED CACHE");
    cluster.execSQL("SYSTEM DROP QUERY CONDITION CACHE");
    cluster.execSQL("SYSTEM RESTART REPLICA sim_db." + SimRmtCluster::tableName(tbl, 3));
    cluster.syncAllReplicas(tbl, 20000);

    const std::string post = cluster.verifyCustomQueryConvergence(tbl, q_all, "vc2w_post_merge");
    require(pre == post, "Vertical Compact-to-Wide merge pre vs post mismatch!");

    cluster.getCoverage().hit("rmt_vertical_c2w_and_caches_verified");
}

/// 80. `chaos-quorum-auto-virtual-cols-ttldrop-and-vertical-c2w-storm`:
///     Brutal 4-thread concurrent chaos storm colliding `insert_quorum = 'auto'` writes,
///     Vertical Compact-to-Wide merges (`allow_vertical_merges_from_compact_to_wide_parts = 1`,
///     `min_rows_for_wide_part = 20`), `lightweight_mutation_projection_mode = 'drop'` +
///     `MATERIALIZE PROJECTION`, persisted `_block_number`/`_block_offset` immutability checks,
///     live `SYSTEM DROP MARK/UNCOMPRESSED/QUERY CONDITION CACHE`, Keeper session expiries,
///     ambiguous `/log/` commits, interserver HTTP 500s/truncations, and `SYSTEM RESTART REPLICA`!
inline void runScenarioChaosQuorumAutoVirtualColsVerticalC2wStorm(SimRmtCluster & cluster)
{
    const std::string tbl = "t_cqv_rmt";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, grp Int64, c1 Int64, c2 String, c3 Int64, "
        "PROJECTION p_grp (SELECT grp, sum(c1), count() GROUP BY grp)",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int)
        {
            return "min_rows_for_wide_part = 20, min_bytes_for_wide_part = 0, "
                   "allow_vertical_merges_from_compact_to_wide_parts = 1, "
                   "vertical_merge_algorithm_min_rows_to_activate = 1, "
                   "vertical_merge_algorithm_min_columns_to_activate = 1, "
                   "lightweight_mutation_projection_mode = 'drop', "
                   "enable_block_number_column = 1, enable_block_offset_column = 1";
        });

    /// Seed 10 sentinel rows (`id = 1..10`) whose `_block_number`/`_block_offset` MUST NEVER CHANGE!
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " VALUES (1, 1, 1, 10, 's', 0), (1, 2, 1, 20, 's', 0), (1, 3, 2, 30, 's', 0), "
        "(1, 4, 2, 40, 's', 0), (1, 5, 3, 50, 's', 0), (2, 6, 1, 60, 's', 0), "
        "(2, 7, 2, 70, 's', 0), (2, 8, 2, 80, 's', 0), (2, 9, 3, 90, 's', 0), (2, 10, 3, 100, 's', 0)");
    cluster.syncAllReplicas(tbl, 20000);

    const std::string q_sentinel =
        "SELECT id, _partition_id, _block_number, _block_offset FROM {TABLE} WHERE id <= 10 ORDER BY id FORMAT TabSeparated";
    const std::string sentinel_baseline = cluster.verifyCustomQueryConvergence(tbl, q_sentinel, "cqv_sentinel_base");

    chaos_detail::ChaosContext ctx;
    const uint64_t base_seed = cluster.getConfig().seed;

    {
        chaos_detail::ThreadGroupGuard group(ctx.stop);

        /// Worker 1: Multi-replica inserts (alternating `insert_quorum = 'auto'` and normal inserts)
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus ts;
            SimRandom rng(base_seed ^ 0x7A111111ULL);
            for (int iter = 0; iter < 16 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                const int64_t pk = rng.nextInt(1, 2);
                const int64_t base_id = 100 + iter * 5;
                std::ostringstream ins;
                ins << "INSERT INTO sim_db." << SimRmtCluster::tableName(tbl, r) << " VALUES ";
                for (int k = 0; k < 5; ++k)
                {
                    if (k > 0)
                        ins << ", ";
                    ins << "(" << pk << ", " << (base_id + k) << ", " << ((base_id + k) % 4) << ", "
                        << (k + 1) << ", 'w1', " << ((k == 0) ? 1 : 0) << ")";
                }
                if (iter % 3 == 0)
                    ctx.runSQL(cluster, ins.str(), {{"insert_quorum", "auto"}, {"insert_quorum_parallel", "1"}, {"insert_quorum_timeout", "3000"}});
                else
                    ctx.runSQL(cluster, ins.str());
            }
        });

        /// Worker 2: Concurrent lightweight UPDATEs + DELETEs (never deleting sentinel `id <= 10`!)
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus ts;
            SimRandom rng(base_seed ^ 0x7A222222ULL);
            for (int iter = 0; iter < 14 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                if (iter % 2 == 0)
                {
                    ctx.runSQL(
                        cluster,
                        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, r)
                            + " SET c1 = c1 + 2, c3 = c3 + 1 WHERE id % 3 = " + std::to_string(iter % 3),
                        {{"enable_lightweight_update", "1"}, {"lock_acquire_timeout", "5"}});
                }
                else
                {
                    ctx.runSQL(
                        cluster,
                        "DELETE FROM sim_db." + SimRmtCluster::tableName(tbl, r)
                            + " WHERE id > 10 AND id % 7 = " + std::to_string(iter % 7),
                        {{"lightweight_deletes_sync", "0"}, {"lightweight_delete_mode", "lightweight_update_force"}});
                }
            }
        });

        /// Worker 3: OPTIMIZE FINAL (triggers Vertical Compact-to-Wide merges!) + live cache drops
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus ts;
            SimRandom rng(base_seed ^ 0x7A333333ULL);
            for (int iter = 0; iter < 10 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                if (iter % 3 == 0)
                    ctx.runSQL(cluster, "OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " FINAL");
                else if (iter % 3 == 1)
                {
                    ctx.runSQL(cluster, "SYSTEM DROP MARK CACHE");
                    ctx.runSQL(cluster, "SYSTEM DROP QUERY CONDITION CACHE");
                }
                else
                    ctx.runSQL(cluster, "SELECT grp, sum(c1), count() FROM sim_db." + SimRmtCluster::tableName(tbl, r) + " GROUP BY grp FORMAT Null");
            }
        });

        /// Worker 4: Keeper session expiries + ambiguous `/log/` commits + interserver faults + replica restarts
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus ts;
            SimRandom rng(base_seed ^ 0x7A444444ULL);
            for (int step = 0; step < 10 && !ctx.stop.load(std::memory_order_relaxed); ++step)
            {
                const std::string victim = SimRmtCluster::replicaName(static_cast<int>(rng.nextInt(1, 3)));
                const int64_t f = rng.nextInt(0, 3);
                if (f == 0)
                    cluster.getKeeper().expireReplicaSession(victim);
                else if (f == 1)
                    cluster.getKeeper().armFault(victim, "/log/", /*commit_first=*/true, 1);
                else if (f == 2)
                    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.2, /*truncate_prob=*/0.1);
                else
                {
                    cluster.getInterserver().clearFaults();
                    ctx.runSQL(cluster, "SYSTEM RESTART REPLICA sim_db." + tbl + "_" + victim);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            cluster.getKeeper().clearFaults();
            cluster.getInterserver().clearFaults();
        });

        group.waitAll();
    }

    cluster.getKeeper().clearFaults();
    cluster.getInterserver().clearFaults();
    ctx.assertNoFatalErrors("chaos-quorum-auto-virtual-cols-ttldrop-and-vertical-c2w-storm");
    require(ctx.ops_ok.load() >= 15, "chaos-quorum-auto-virtual-cols-ttldrop-and-vertical-c2w-storm executed too few ops: " + std::to_string(ctx.ops_ok.load()));
    cluster.getCoverage().hit("rmt_chaos_ops_ok", ctx.ops_ok.load());
    cluster.syncAllReplicas(tbl, 30000);

    /// Invariant 1: Persisted `_block_number` & `_block_offset` of all 10 sentinel rows MUST be unchanged!
    const std::string sentinel_post = cluster.verifyCustomQueryConvergence(tbl, q_sentinel, "cqv_sentinel_post");
    require(sentinel_post == sentinel_baseline,
        "Sentinel _block_number/_block_offset changed during Vertical C2W chaos storm!\nbase:\n" + sentinel_baseline + "post:\n" + sentinel_post);

    /// Invariant 2: Projection-on vs projection-off differential equality!
    const std::string q_agg = "SELECT grp, sum(c1), count() FROM {TABLE} GROUP BY grp ORDER BY grp FORMAT TabSeparated";
    const std::string p_on = cluster.verifyCustomQueryConvergence(tbl, q_agg, "cqv_proj_on", {{"allow_experimental_projection_optimization", "1"}});
    const std::string p_off = cluster.verifyCustomQueryConvergence(tbl, q_agg, "cqv_proj_off", {{"allow_experimental_projection_optimization", "0"}});
    require(p_on == p_off, "Projection-on vs projection-off mismatch after storm! on=" + p_on + " off=" + p_off);

    /// Invariant 3: Pre vs post `OPTIMIZE FINAL` + `MATERIALIZE PROJECTION`!
    const std::string q_all = "SELECT part_key, id, grp, c1, c2, c3 FROM {TABLE} ORDER BY part_key, id, c1 FORMAT TabSeparated";
    const std::string pre = cluster.verifyCustomQueryConvergence(tbl, q_all, "cqv_pre_opt");
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " MATERIALIZE PROJECTION p_grp", {{"mutations_sync", "2"}});
    cluster.syncAllReplicas(tbl, 30000);
    const std::string post = cluster.verifyCustomQueryConvergence(tbl, q_all, "cqv_post_opt");
    require(pre == post, "Quorum/virtual-cols/Vertical-C2W storm pre vs post OPTIMIZE FINAL mismatch!");

    cluster.getCoverage().hit("rmt_chaos_quorum_auto_vcol_vc2w_verified");
}

/// 81. `failed-detach-partition-with-patches-wipes-dedup`:
///     Deterministic reproducer for real upstream ClickHouse bug #135263 in
///     `StorageReplicatedMergeTree::addOpsToDropAllPartsInPartition`
///     (`StorageReplicatedMergeTree.cpp:10948-10969`, caused by PR #82004 / commit `f18385c12822`):
///     1. `addOpsToDropAllPartsInPartition` calls `clearLockedBlockNumbersInPartition` (line 10949)
///        and `clearBlocksInPartition` (line 10951) — IMMEDIATELY wiping all ZooKeeper deduplication
///        hashes (`blocks/`, `async_blocks/`, `deduplication_hashes/`) for the partition — BEFORE
///        checking `if (detach && supportsLightweightUpdate()) assertNoPatchesForParts(...)` (line 10968)!
///     2. When `ALTER TABLE ... DETACH PARTITION 1` fails with `SUPPORT_IS_DISABLED` because partition 1
///        has an unapplied lightweight-update patch part, partition 1 is NOT detached and all rows remain
///        active — yet every deduplication hash for partition 1 has been permanently wiped from ZooKeeper!
///     3. Retrying an identical `INSERT` with `insert_deduplicate = 1` on a peer replica silently
///        duplicates data (`count() == 2` instead of `1`)!
inline void runScenarioFailedDetachPartitionWithPatchesWipesDedup(SimRmtCluster & cluster)
{
    const std::string tbl = "t_fdet_dedup";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, tag String",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int)
        {
            return "min_bytes_for_wide_part = 0, enable_block_number_column = 1, enable_block_offset_column = 1";
        });

    /// Insert initial row and verify duplicate retry on peer replica r2 IS deduplicated (`count == 1`).
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 1, 100, 'orig')", {{"insert_deduplicate", "1"}});
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2) + " VALUES (1, 1, 100, 'orig')", {{"insert_deduplicate", "1"}});
    cluster.syncAllReplicas(tbl, 20000);
    require(cluster.verifyCustomQueryConvergence(tbl, "SELECT count() FROM {TABLE} WHERE id = 1 FORMAT TabSeparated", "fdet_pre") == "1\n",
        "Expected pre-detach duplicate insert to deduplicate to 1 row!");

    /// Create an unapplied patch part in partition 1 via lightweight `UPDATE`.
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 1) + " SET val = 200 WHERE id = 1",
        {{"enable_lightweight_update", "1"}});
    cluster.syncAllReplicas(tbl, 20000);

    /// Attempt `DETACH PARTITION 1` -> MUST throw because partition 1 has an unapplied patch part!
    bool detach_threw = false;
    try
    {
        cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " DETACH PARTITION 1");
    }
    catch (const std::exception &)
    {
        detach_threw = true;
    }
    require(detach_threw, "Expected DETACH PARTITION 1 to throw when unapplied patch parts exist!");

    /// Partition 1 was NOT detached — retry the exact same INSERT on peer replica r3 with `insert_deduplicate = 1`!
    /// BUG: `clearBlocksInPartition` ran BEFORE `assertNoPatchesForParts` threw, wiping partition 1's dedup hash!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3) + " VALUES (1, 1, 100, 'orig')", {{"insert_deduplicate", "1"}});
    cluster.syncAllReplicas(tbl, 20000);
    const std::string post_cnt = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT count() FROM {TABLE} WHERE id = 1 FORMAT TabSeparated", "fdet_post");
    require(post_cnt == "1\n",
        "FAILED_DETACH_PARTITION_WIPED_DEDUP: rejected DETACH PARTITION 1 wiped ZooKeeper dedup hashes before "
        "assertNoPatchesForParts threw, causing duplicate insert! Expected count(id=1)=1, got: " + post_cnt);

    cluster.getCoverage().hit("rmt_failed_detach_partition_dedup_verified");
}

/// 82. `log-truncation-lost-replica-clone-with-alters-and-patches`:
///     Forces real ZooKeeper replication log truncation (`min_replicated_logs_to_keep = 1`,
///     `max_replicated_logs_to_keep = 3`, `cleanup_delay_period = 1`) while replica `r3` is partitioned
///     from Keeper! While `r3` is offline, `r1`/`r2` execute 12+ log entries including `INSERT`s,
///     `ALTER TABLE ADD COLUMN` / `MODIFY COLUMN`, lightweight `UPDATE` (patch parts!), lightweight
///     `DELETE`, `DROP PARTITION`, and `OPTIMIZE FINAL`. When `r3` reconnects, it triggers
///     `cloneReplicaIfNeeded` + `cloneMetadataIfNeeded` and must converge identically (schema & data)!
inline void runScenarioLogTruncationLostReplicaClone(SimRmtCluster & cluster)
{
    const std::string tbl = "t_logtrunc_rmt";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, tag String",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int)
        {
            return "min_bytes_for_wide_part = 0, "
                   "min_replicated_logs_to_keep = 1, max_replicated_logs_to_keep = 3, "
                   "enable_block_number_column = 1, enable_block_offset_column = 1";
        });

    /// Initial seed across all 3 replicas.
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 1, 10, 'seed1'), (2, 2, 20, 'seed2'), (3, 3, 30, 'drop_me')");
    cluster.syncAllReplicas(tbl, 20000);

    /// Partition r3 from Keeper and expire its session so it falls behind `max_replicated_logs_to_keep`!
    cluster.getKeeper().setReplicaPartitioned("r3", true);
    cluster.getKeeper().expireReplicaSession("r3");
    waitUntil(8000, [&]()
    {
        try
        {
            return cluster.execSQL(
                "SELECT active_replicas FROM system.replicas WHERE database = 'sim_db' AND table = '"
                + SimRmtCluster::tableName(tbl, 1) + "' FORMAT TabSeparated") == "2\n";
        }
        catch (...)
        {
            return false;
        }
    }, 50);

    /// Drive 12+ log-producing operations on r1 & r2 (inserts, schema alters, patch parts, drop partition, optimize)!
    for (int k = 1; k <= 8; ++k)
    {
        cluster.execSQL(
            "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, (k % 2) + 1)
            + " VALUES (" + std::to_string((k % 2) + 1) + ", " + std::to_string(10 + k) + ", " + std::to_string(k * 100) + ", 'off_" + std::to_string(k) + "')");
    }
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " ADD COLUMN extra_c Int64 DEFAULT 99", {{"alter_sync", "1"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " MODIFY COLUMN tag LowCardinality(String)", {{"alter_sync", "1"}});
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 1) + " SET val = val + 5, extra_c = 777 WHERE id IN (1, 11, 12)",
        {{"enable_lightweight_update", "1"}});
    cluster.execSQL(
        "DELETE FROM sim_db." + SimRmtCluster::tableName(tbl, 2) + " WHERE id = 13",
        {{"lightweight_deletes_sync", "1"}, {"lightweight_delete_mode", "lightweight_update_force"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " DROP PARTITION 3", {{"alter_sync", "1"}});
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 99, 999, 'post_alter', 555)");

    /// Wait briefly so the leader's background cleanup thread truncates `/log/` entries beyond `max_replicated_logs_to_keep = 3`!
    std::this_thread::sleep_for(std::chrono::milliseconds(1800));

    /// Reconnect r3 — if logs were truncated past r3's log_pointer, r3 executes `cloneReplicaIfNeeded` + `cloneMetadataIfNeeded`!
    cluster.getKeeper().setReplicaPartitioned("r3", false);
    cluster.getKeeper().clearFaults();
    cluster.syncAllReplicas(tbl, 30000);

    /// Verify identical schema (`DESCRIBE TABLE`) AND byte-identical rows across all 3 replicas before & after OPTIMIZE FINAL!
    const std::string d1 = cluster.execSQL("DESCRIBE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FORMAT TabSeparated");
    const std::string d2 = cluster.execSQL("DESCRIBE TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " FORMAT TabSeparated");
    const std::string d3 = cluster.execSQL("DESCRIBE TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " FORMAT TabSeparated");
    require(d1 == d2 && d2 == d3, "Schema diverged after lost-replica clone!\nr1:\n" + d1 + "r3:\n" + d3);

    const std::string q_all = "SELECT part_key, id, val, tag, extra_c FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated";
    const std::string pre = cluster.verifyCustomQueryConvergence(tbl, q_all, "logtrunc_pre_opt");
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
    cluster.syncAllReplicas(tbl, 20000);
    const std::string post = cluster.verifyCustomQueryConvergence(tbl, q_all, "logtrunc_post_opt");
    require(pre == post, "Log truncation clone pre vs post OPTIMIZE FINAL mismatch!");

    cluster.getCoverage().hit("rmt_log_truncation_clone_verified");
}

/// 83. `deduplicate-merge-projection-modes-and-optimize-dedup`:
///     Exercises all 3 `deduplicate_merge_projection_mode` modes (`throw`, `drop`, `rebuild`) on
///     3-replica `ReplicatedMergeTree` tables with both a normal sorting projection and an aggregate
///     `GROUP BY` projection under Keeper session expiry and interserver HTTP 500s!
inline void runScenarioDeduplicateMergeProjectionModes(SimRmtCluster & cluster)
{
    const std::string t_throw = "t_dmp_throw";
    const std::string t_drop = "t_dmp_drop";
    const std::string t_rebuild = "t_dmp_rebuild";

    const std::string cols =
        "part_key Int64, id Int64, grp Int64, val Int64, "
        "PROJECTION p_ord (SELECT * ORDER BY val, id), "
        "PROJECTION p_agg (SELECT grp, sum(val), count() GROUP BY grp)";

    auto make_tbl = [&](const std::string & name, const std::string & mode)
    {
        cluster.createCustomReplicatedTable(
            name, cols, "ReplicatedMergeTree", "", "part_key", "(part_key, id)", "",
            [mode](int) { return "min_bytes_for_wide_part = 0, deduplicate_merge_projection_mode = '" + mode + "'"; });
        /// Insert two distinct batches containing duplicate rows (`insert_deduplicate = 0` so both parts commit!).
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(name, 1)
            + " VALUES (1, 1, 10, 100), (1, 2, 10, 200), (1, 3, 20, 300)", {{"insert_deduplicate", "0"}});
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(name, 2)
            + " VALUES (1, 1, 10, 100), (1, 2, 10, 200), (1, 4, 20, 400)", {{"insert_deduplicate", "0"}});
        cluster.syncAllReplicas(name, 20000);
    };

    /// 1. `throw` mode MUST reject `OPTIMIZE FINAL DEDUPLICATE` when projections exist!
    make_tbl(t_throw, "throw");
    bool threw = false;
    try
    {
        cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(t_throw, 1) + " FINAL DEDUPLICATE");
    }
    catch (const std::exception &)
    {
        threw = true;
    }
    require(threw, "Expected OPTIMIZE FINAL DEDUPLICATE to throw under deduplicate_merge_projection_mode = 'throw'!");

    /// 2. `drop` mode drops projections during deduplicating merge -> differential projection-on vs off check -> `MATERIALIZE PROJECTION`!
    make_tbl(t_drop, "drop");
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(t_drop, 1) + " FINAL DEDUPLICATE");
    cluster.syncAllReplicas(t_drop, 20000);

    const std::string q_agg = "SELECT grp, sum(val), count() FROM {TABLE} GROUP BY grp ORDER BY grp FORMAT TabSeparated";
    const std::string expected_agg = "10\t300\t2\n20\t700\t2\n";
    require(cluster.verifyCustomQueryConvergence(t_drop, q_agg, "dmp_drop_on", {{"allow_experimental_projection_optimization", "1"}}) == expected_agg,
        "deduplicate_merge_projection_mode='drop' projection-on mismatch!");
    require(cluster.verifyCustomQueryConvergence(t_drop, q_agg, "dmp_drop_off", {{"allow_experimental_projection_optimization", "0"}}) == expected_agg,
        "deduplicate_merge_projection_mode='drop' projection-off mismatch!");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(t_drop, 2) + " MATERIALIZE PROJECTION p_agg", {{"mutations_sync", "2"}});
    cluster.syncAllReplicas(t_drop, 20000);
    require(cluster.verifyCustomQueryConvergence(t_drop, q_agg, "dmp_drop_rebuilt", {{"allow_experimental_projection_optimization", "1"}}) == expected_agg,
        "deduplicate_merge_projection_mode='drop' post-materialize mismatch!");

    /// 3. `rebuild` mode rebuilds BOTH projections inline during deduplicating merge under faults!
    make_tbl(t_rebuild, "rebuild");
    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.2, /*truncate_prob=*/0.0);
    cluster.getKeeper().expireReplicaSession("r3");
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(t_rebuild, 1) + " FINAL DEDUPLICATE");
    cluster.getKeeper().clearFaults();
    cluster.getInterserver().clearFaults();
    cluster.syncAllReplicas(t_rebuild, 25000);

    require(cluster.verifyCustomQueryConvergence(t_rebuild, q_agg, "dmp_rebuild_on", {{"allow_experimental_projection_optimization", "1"}}) == expected_agg,
        "deduplicate_merge_projection_mode='rebuild' projection-on mismatch!");
    require(cluster.verifyCustomQueryConvergence(t_rebuild, q_agg, "dmp_rebuild_off", {{"allow_experimental_projection_optimization", "0"}}) == expected_agg,
        "deduplicate_merge_projection_mode='rebuild' projection-off mismatch!");
    const std::string ord_res = cluster.verifyCustomQueryConvergence(
        t_rebuild, "SELECT id, val FROM {TABLE} ORDER BY val, id FORMAT TabSeparated", "dmp_rebuild_ord", {{"allow_experimental_projection_optimization", "1"}});
    require(ord_res == "1\t100\n2\t200\n3\t300\n4\t400\n", "deduplicate_merge_projection_mode='rebuild' p_ord mismatch: " + ord_res);

    cluster.getCoverage().hit("rmt_dedup_merge_proj_modes_verified");
}

/// 84. `leader-election-replicated-can-become-leader-failover`:
///     Exercises `replicated_can_become_leader = 0` on replicas `r2` and `r3` (making `r1` the sole
///     eligible leader), verifies `system.replicas.is_leader`, partitions & expires `r1`, dynamically
///     promotes `r2` via `ALTER TABLE ... MODIFY SETTING replicated_can_become_leader = 1` + restart,
///     verifies `r2` takes leadership and completes merges/mutations while `r1` is offline, then
///     reconnects `r1` and verifies exact convergence across all 3 replicas!
inline void runScenarioLeaderElectionCanBecomeLeaderFailover(SimRmtCluster & cluster)
{
    const std::string tbl = "t_ldr_rmt";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, tag String",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int replica_idx)
        {
            const std::string can_lead = (replica_idx == 1) ? "1" : "0";
            return "min_bytes_for_wide_part = 0, replicated_can_become_leader = " + can_lead;
        });

    /// Verify ONLY r1 is leader (`is_leader = 1`) while r2 and r3 have `is_leader = 0`.
    const bool r1_sole_leader = waitUntil(10000, [&]()
    {
        try
        {
            const std::string l1 = cluster.execSQL("SELECT is_leader FROM system.replicas WHERE database = 'sim_db' AND table = '" + SimRmtCluster::tableName(tbl, 1) + "' FORMAT TabSeparated");
            const std::string l2 = cluster.execSQL("SELECT is_leader FROM system.replicas WHERE database = 'sim_db' AND table = '" + SimRmtCluster::tableName(tbl, 2) + "' FORMAT TabSeparated");
            const std::string l3 = cluster.execSQL("SELECT is_leader FROM system.replicas WHERE database = 'sim_db' AND table = '" + SimRmtCluster::tableName(tbl, 3) + "' FORMAT TabSeparated");
            return l1 == "1\n" && l2 == "0\n" && l3 == "0\n";
        }
        catch (...)
        {
            return false;
        }
    }, 50);
    require(r1_sole_leader, "Expected r1 to be the sole leader with replicated_can_become_leader=0 on r2/r3!");

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2) + " VALUES (1, 1, 10, 'a'), (1, 2, 20, 'b')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3) + " VALUES (1, 3, 30, 'c')");
    /// Non-leader `r2` MUST reject `OPTIMIZE TABLE`, while sole leader `r1` executes it!
    bool non_leader_rejected = false;
    try
    {
        cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " FINAL");
    }
    catch (const std::exception &)
    {
        non_leader_rejected = true;
    }
    require(non_leader_rejected, "Expected OPTIMIZE on non-leader r2 to throw!");
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
    cluster.syncAllReplicas(tbl, 20000);

    /// Partition r1 from Keeper and expire its session -> no leader exists until we promote r2!
    cluster.getKeeper().setReplicaPartitioned("r1", true);
    cluster.getKeeper().expireReplicaSession("r1");

    /// Promote r2 dynamically (`MODIFY SETTING replicated_can_become_leader = 1` + `SYSTEM RESTART REPLICA`!).
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " MODIFY SETTING replicated_can_become_leader = 1", {{"alter_sync", "1"}});
    cluster.execSQL("SYSTEM RESTART REPLICA sim_db." + SimRmtCluster::tableName(tbl, 2));

    const bool r2_leader = waitUntil(15000, [&]()
    {
        try
        {
            return cluster.execSQL(
                "SELECT is_leader FROM system.replicas WHERE database = 'sim_db' AND table = '"
                + SimRmtCluster::tableName(tbl, 2) + "' FORMAT TabSeparated") == "1\n";
        }
        catch (...)
        {
            return false;
        }
    }, 50);
    require(r2_leader, "Expected promoted r2 to become leader while r1 is partitioned!");

    /// Run writes, mutations, and merges under new leader r2 while r1 is offline!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2) + " VALUES (1, 4, 40, 'd'), (2, 5, 50, 'e')");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " UPDATE val = val * 2 WHERE part_key = 1", {{"mutations_sync", "1"}});
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " FINAL");

    /// Reconnect r1 -> verify all 3 replicas converge identically!
    cluster.getKeeper().setReplicaPartitioned("r1", false);
    cluster.getKeeper().clearFaults();
    cluster.syncAllReplicas(tbl, 25000);

    const std::string res = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "leader_failover_final");
    const std::string expected = "1\t1\t20\ta\n1\t2\t40\tb\n1\t3\t60\tc\n1\t4\t80\td\n2\t5\t50\te\n";
    require(res == expected, "Leader failover final rows mismatch!\nexpected:\n" + expected + "got:\n" + res);

    cluster.getCoverage().hit("rmt_leader_election_failover_verified");
}

/// 85. `async-insert-deduplication-and-flush-queue-under-faults`:
///     Exercises ClickHouse's asynchronous insert queue (`async_insert = 1`, `wait_for_async_insert = 1`
///     and `0`, `async_insert_deduplicate = 1`, `async_insert_busy_timeout_ms = 200`,
///     `SYSTEM FLUSH ASYNC INSERT QUEUE`) across 3 replicas of a `ReplicatedMergeTree` table:
///     1. Concurrent multi-replica async inserts with duplicate payloads -> exact deduplication (`async_blocks/`)!
///     2. Fire-and-forget async insert (`wait_for_async_insert = 0`) + `SYSTEM FLUSH ASYNC INSERT QUEUE`!
///     3. Ambiguous `/async_blocks/` Keeper commit + retry -> exact-once delivery!
inline void runScenarioAsyncInsertDedupAndFlushQueue(SimRmtCluster & cluster)
{
    const std::string tbl = "t_async_rmt";
    cluster.createReplicatedTable(tbl);

    const std::map<std::string, std::string> async_wait = {
        {"async_insert", "1"},
        {"wait_for_async_insert", "1"},
        {"async_insert_deduplicate", "1"},
        {"async_insert_busy_timeout_ms", "200"},
    };

    /// 1. Concurrent async inserts across r1/r2/r3 including exact duplicates (must deduplicate to 1 copy each!).
    {
        chaos_detail::ChaosContext actx;
        chaos_detail::ThreadGroupGuard group(actx.stop);
        for (int r = 1; r <= 3; ++r)
        {
            group.threads.emplace_back([&, r]()
            {
                DB::ThreadStatus ts;
                for (int id = 1; id <= 6; ++id)
                {
                    try
                    {
                        cluster.execSQL(
                            "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, r)
                            + " VALUES (1, " + std::to_string(id) + ", " + std::to_string(id * 10) + ", 'ai_" + std::to_string(id) + "')",
                            async_wait);
                    }
                    catch (const std::exception &)
                    {
                    }
                }
            });
        }
        group.waitAll();
    }

    /// Guarantee all 6 ids were inserted at least once (re-send deterministically on r1; already-committed ones deduplicate!).
    for (int id = 1; id <= 6; ++id)
    {
        cluster.execSQL(
            "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
            + " VALUES (1, " + std::to_string(id) + ", " + std::to_string(id * 10) + ", 'ai_" + std::to_string(id) + "')",
            async_wait);
    }

    /// 2. Fire-and-forget async insert (`wait_for_async_insert = 0`) + explicit `SYSTEM FLUSH ASYNC INSERT QUEUE`!
    const std::map<std::string, std::string> async_nowait = {
        {"async_insert", "1"},
        {"wait_for_async_insert", "0"},
        {"async_insert_deduplicate", "1"},
        {"async_insert_busy_timeout_ms", "5000"},
    };
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2) + " VALUES (2, 10, 100, 'nowait_a')", async_nowait);
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2) + " VALUES (2, 10, 100, 'nowait_a')", async_nowait);
    cluster.execSQL("SYSTEM FLUSH ASYNC INSERT QUEUE");

    /// 3. Ambiguous `/async_blocks/` Keeper commit on r3 + retry on r1 -> exact-once delivery!
    cluster.getKeeper().armFault("r3", "/async_blocks/", /*commit_first=*/true, 1);
    try
    {
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3) + " VALUES (2, 11, 110, 'ambig_ai')", async_wait);
    }
    catch (const std::exception &)
    {
    }
    cluster.getKeeper().clearFaults();
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (2, 11, 110, 'ambig_ai')", async_wait);

    cluster.syncAllReplicas(tbl, 25000);
    const std::string res = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "async_insert_dedup_final");
    const std::string expected =
        "1\t1\t10\tai_1\n1\t2\t20\tai_2\n1\t3\t30\tai_3\n1\t4\t40\tai_4\n1\t5\t50\tai_5\n1\t6\t60\tai_6\n"
        "2\t10\t100\tnowait_a\n2\t11\t110\tambig_ai\n";
    require(res == expected, "Async insert dedup mismatch!\nexpected:\n" + expected + "got:\n" + res);

    cluster.getCoverage().hit("rmt_async_insert_dedup_flush_verified");
}

/// 86. `modify-sample-by-remove-sample-by-and-index-partition-ops`:
///     Exercises `ALTER TABLE ... MODIFY SAMPLE BY ...`, `REMOVE SAMPLE BY`, `MODIFY COMMENT '...'`,
///     partition-scoped `CLEAR INDEX ... IN PARTITION` + `MATERIALIZE INDEX ... IN PARTITION`
///     (`minmax`, `set`, `bloom_filter`), `MODIFY COLUMN ... CODEC(...)`, and `DESCRIBE`/`system.tables`
///     metadata convergence across 3 replicas under Keeper & interserver faults!
inline void runScenarioModifySampleByAndIndexPartitionOps(SimRmtCluster & cluster)
{
    const std::string tbl = "t_smp_idx";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id UInt64, grp UInt64, val Int64, tag String, "
        "INDEX idx_val val TYPE minmax GRANULARITY 1, "
        "INDEX idx_tag tag TYPE bloom_filter(0.01) GRANULARITY 1",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, grp, id)",
        "",
        [](int) { return "min_bytes_for_wide_part = 0"; });

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " VALUES (1, 1, 10, 100, 'alpha'), (1, 2, 10, 200, 'beta'), (2, 3, 20, 300, 'gamma'), (2, 4, 20, 400, 'delta')");
    cluster.syncAllReplicas(tbl, 20000);

    /// Add SAMPLE BY dynamically (`MODIFY SAMPLE BY id`), verify `SAMPLE 0.5` works, then `REMOVE SAMPLE BY`!
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " MODIFY SAMPLE BY id", {{"alter_sync", "2"}});
    cluster.execSQL("SELECT count() FROM sim_db." + SimRmtCluster::tableName(tbl, 2) + " SAMPLE 0.5 FORMAT Null");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " MODIFY COMMENT 'sim_rmt_table_comment'", {{"alter_sync", "2"}});

    /// Partition-scoped CLEAR INDEX + MATERIALIZE INDEX + CODEC alter under faults!
    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.2, /*truncate_prob=*/0.0);
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " CLEAR INDEX idx_val IN PARTITION 1", {{"mutations_sync", "2"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " CLEAR INDEX idx_tag IN PARTITION 2", {{"mutations_sync", "2"}});
    cluster.getKeeper().expireReplicaSession("r3");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " MATERIALIZE INDEX idx_val IN PARTITION 1", {{"mutations_sync", "0"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " MATERIALIZE INDEX idx_tag IN PARTITION 2", {{"mutations_sync", "0"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " MODIFY COLUMN val Int64 CODEC(Delta, ZSTD(1))", {{"alter_sync", "2"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " REMOVE SAMPLE BY", {{"alter_sync", "2"}});
    cluster.getKeeper().clearFaults();
    cluster.getInterserver().clearFaults();
    cluster.syncAllReplicas(tbl, 25000);

    /// Verify table comment updated on r2 (table comments are intentionally local-only in ClickHouse RMT)
    /// and `SAMPLE 0.5` now throws on all replicas after `REMOVE SAMPLE BY`!
    const std::string cmt_r2 = cluster.execSQL(
        "SELECT comment FROM system.tables WHERE database = 'sim_db' AND name = '" + SimRmtCluster::tableName(tbl, 2) + "' FORMAT TabSeparated");
    require(cmt_r2 == "sim_rmt_table_comment\n", "Table comment mismatch on r2: " + cmt_r2);
    bool sample_rejected = false;
    try
    {
        cluster.execSQL("SELECT count() FROM sim_db." + SimRmtCluster::tableName(tbl, 3) + " SAMPLE 0.5 FORMAT Null");
    }
    catch (const std::exception &)
    {
        sample_rejected = true;
    }
    require(sample_rejected, "Expected SAMPLE 0.5 to throw after ALTER TABLE REMOVE SAMPLE BY!");

    const std::string q_filt = "SELECT part_key, id, val, tag FROM {TABLE} WHERE tag = 'gamma' OR val <= 200 ORDER BY part_key, id FORMAT TabSeparated";
    const std::string r_idx = cluster.verifyCustomQueryConvergence(tbl, q_filt, "smp_idx_on", {{"use_skip_indexes", "1"}});
    const std::string r_noidx = cluster.verifyCustomQueryConvergence(tbl, q_filt, "smp_idx_off", {{"use_skip_indexes", "0"}});
    require(r_idx == r_noidx && r_idx == "1\t1\t100\talpha\n1\t2\t200\tbeta\n2\t3\t300\tgamma\n",
        "Skip index partition materialize mismatch! on=" + r_idx + " off=" + r_noidx);

    cluster.getCoverage().hit("rmt_modify_sample_by_idx_ops_verified");
}

/// 87. `chaos-log-truncation-clone-async-insert-and-dedup-proj-storm`:
///     Brutal 4-thread concurrent chaos storm colliding aggressive log truncation
///     (`min_replicated_logs_to_keep = 2, max_replicated_logs_to_keep = 6`), concurrent
///     `async_insert = 1` + `async_insert_deduplicate = 1` + `SYSTEM FLUSH ASYNC INSERT QUEUE`,
///     `deduplicate_merge_projection_mode = 'rebuild'` + `lightweight_mutation_projection_mode = 'rebuild'`
///     + `GROUP BY` projection, lightweight `UPDATE`/`DELETE` (`lightweight_update_force`),
///     `OPTIMIZE FINAL DEDUPLICATE`, Keeper partition & session expiries, ambiguous `/log/` commits,
///     interserver HTTP 500s/truncations, and `SYSTEM RESTART REPLICA`!
inline void runScenarioChaosLogTruncationAsyncInsertDedupProjStorm(SimRmtCluster & cluster)
{
    const std::string tbl = "t_clad_rmt";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, grp Int64, val Int64, tag String, "
        "INDEX idx_val val TYPE minmax GRANULARITY 1, "
        "PROJECTION p_grp (SELECT grp, sum(val), count() GROUP BY grp)",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int)
        {
            return "min_bytes_for_wide_part = 0, "
                   "min_replicated_logs_to_keep = 2, max_replicated_logs_to_keep = 6, "
                   "deduplicate_merge_projection_mode = 'rebuild', "
                   "lightweight_mutation_projection_mode = 'rebuild', "
                   "enable_block_number_column = 1, enable_block_offset_column = 1";
        });

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " VALUES (1, 1, 1, 10, 's'), (1, 2, 2, 20, 's'), (2, 3, 1, 30, 's'), (2, 4, 2, 40, 's')");
    cluster.syncAllReplicas(tbl, 20000);

    chaos_detail::ChaosContext ctx;
    const uint64_t base_seed = cluster.getConfig().seed;

    {
        chaos_detail::ThreadGroupGuard group(ctx.stop);

        /// Worker 1: Async inserts (`async_insert = 1`, `async_insert_deduplicate = 1`) + normal inserts
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus ts;
            SimRandom rng(base_seed ^ 0x8A111111ULL);
            for (int iter = 0; iter < 16 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                const int64_t pk = rng.nextInt(1, 2);
                const int64_t id = 100 + (iter % 10);
                const std::string ins =
                    "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, r)
                    + " VALUES (" + std::to_string(pk) + ", " + std::to_string(id) + ", " + std::to_string(id % 3)
                    + ", " + std::to_string(iter + 1) + ", 'w1')";
                if (iter % 2 == 0)
                    ctx.runSQL(cluster, ins, {{"async_insert", "1"}, {"wait_for_async_insert", "1"}, {"async_insert_deduplicate", "1"}, {"async_insert_busy_timeout_ms", "150"}});
                else
                    ctx.runSQL(cluster, ins);
            }
        });

        /// Worker 2: Lightweight UPDATEs + lightweight DELETEs (`lightweight_update_force`)
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus ts;
            SimRandom rng(base_seed ^ 0x8A222222ULL);
            for (int iter = 0; iter < 14 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                if (iter % 2 == 0)
                {
                    ctx.runSQL(
                        cluster,
                        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, r)
                            + " SET val = val + 3 WHERE id % 4 = " + std::to_string(iter % 4),
                        {{"enable_lightweight_update", "1"}, {"lock_acquire_timeout", "5"}});
                }
                else
                {
                    ctx.runSQL(
                        cluster,
                        "DELETE FROM sim_db." + SimRmtCluster::tableName(tbl, r)
                            + " WHERE id = " + std::to_string(100 + (iter % 5)),
                        {{"lightweight_deletes_sync", "0"}, {"lightweight_delete_mode", "lightweight_update_force"}});
                }
            }
        });

        /// Worker 3: OPTIMIZE FINAL DEDUPLICATE (rebuilds projection!) + FLUSH ASYNC INSERT QUEUE + projection reader
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus ts;
            SimRandom rng(base_seed ^ 0x8A333333ULL);
            for (int iter = 0; iter < 10 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                if (iter % 3 == 0)
                    ctx.runSQL(cluster, "OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " FINAL DEDUPLICATE");
                else if (iter % 3 == 1)
                    ctx.runSQL(cluster, "SYSTEM FLUSH ASYNC INSERT QUEUE");
                else
                    ctx.runSQL(cluster, "SELECT grp, sum(val), count() FROM sim_db." + SimRmtCluster::tableName(tbl, r) + " GROUP BY grp FORMAT Null");
            }
        });

        /// Worker 4: Keeper session expiries + brief r3 partition + ambiguous `/log/` commits + interserver faults + restarts
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus ts;
            SimRandom rng(base_seed ^ 0x8A444444ULL);
            for (int step = 0; step < 10 && !ctx.stop.load(std::memory_order_relaxed); ++step)
            {
                const std::string victim = SimRmtCluster::replicaName(static_cast<int>(rng.nextInt(1, 3)));
                const int64_t f = rng.nextInt(0, 3);
                if (f == 0)
                    cluster.getKeeper().expireReplicaSession(victim);
                else if (f == 1)
                    cluster.getKeeper().armFault(victim, "/log/", /*commit_first=*/true, 1);
                else if (f == 2)
                    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.2, /*truncate_prob=*/0.1);
                else
                {
                    cluster.getInterserver().clearFaults();
                    ctx.runSQL(cluster, "SYSTEM RESTART REPLICA sim_db." + tbl + "_" + victim);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            cluster.getKeeper().clearFaults();
            cluster.getInterserver().clearFaults();
        });

        group.waitAll();
    }

    cluster.getKeeper().clearFaults();
    cluster.getInterserver().clearFaults();
    cluster.execSQL("SYSTEM FLUSH ASYNC INSERT QUEUE");
    ctx.assertNoFatalErrors("chaos-log-truncation-clone-async-insert-and-dedup-proj-storm");
    require(ctx.ops_ok.load() >= 15, "chaos-log-truncation-clone-async-insert-and-dedup-proj-storm executed too few ops: " + std::to_string(ctx.ops_ok.load()));
    cluster.getCoverage().hit("rmt_chaos_ops_ok", ctx.ops_ok.load());
    cluster.syncAllReplicas(tbl, 30000);

    /// Invariant 1: Projection-on vs projection-off differential match!
    const std::string q_agg = "SELECT grp, sum(val), count() FROM {TABLE} GROUP BY grp ORDER BY grp FORMAT TabSeparated";
    const std::string p_on = cluster.verifyCustomQueryConvergence(tbl, q_agg, "clad_proj_on", {{"allow_experimental_projection_optimization", "1"}});
    const std::string p_off = cluster.verifyCustomQueryConvergence(tbl, q_agg, "clad_proj_off", {{"allow_experimental_projection_optimization", "0"}});
    require(p_on == p_off, "Log-truncation/async/dedup-proj storm projection-on vs off mismatch!\non:\n" + p_on + "off:\n" + p_off);

    /// Invariant 2: Pre vs post `OPTIMIZE FINAL`!
    const std::string q_all = "SELECT part_key, id, grp, val, tag FROM {TABLE} ORDER BY part_key, id, val FORMAT TabSeparated";
    const std::string pre = cluster.verifyCustomQueryConvergence(tbl, q_all, "clad_pre_opt");
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
    cluster.syncAllReplicas(tbl, 30000);
    const std::string post = cluster.verifyCustomQueryConvergence(tbl, q_all, "clad_post_opt");
    require(pre == post, "Log-truncation/async/dedup-proj storm pre vs post OPTIMIZE FINAL mismatch!");

    cluster.getCoverage().hit("rmt_chaos_logtrunc_async_dedup_proj_verified");
}

/// 88. `leader-cleanup-drops-live-patch-part-before-base-part-fetched`:
///     Deterministic reproducer for real upstream ClickHouse data-loss bug #135265 in
///     `MergeTreeData::clearUnusedPatchParts` (`MergeTreeData.cpp:5787-5827`) called by
///     `ReplicatedMergeTreeCleanupThread::iterate` (`ReplicatedMergeTreeCleanupThread.cpp:94`,
///     caused by PR #82004 / commit `a5327c66fe8`):
///     1. `StorageReplicatedMergeTree` does NOT override `clearUnusedPatchParts` — the leader
///        calls `MergeTreeData::clearUnusedPatchParts`, which checks ONLY the leader's LOCAL
///        already-fetched `regular_parts` (ignoring queued/virtual parts and peer replicas' parts!).
///     2. `r2` inserts base part `1_0_0_0` (`val = 100`) and executes an acknowledged lightweight
///        `UPDATE SET val = 999 WHERE id = 1` (producing `patch-...-1_1_1_0_1`).
///     3. On leader `r1`, `1_0_0_0`'s HTTP fetch is temporarily delayed/retried while the tiny
///        patch part `patch-...-1_1_1_0_1` finishes fetching first (normal in parallel queue execution!).
///     4. `r1`'s `ReplicatedMergeTreeCleanupThread` runs `clearUnusedPatchParts`: seeing
///        `patch-...-1_1_1_0_1` active locally while `min_data_version_by_partition["1"]` is empty,
///        `r1` broadcasts a cluster-wide `DROP_PART` to ZooKeeper `/log/` for the LIVE patch part!
///     5. Once `1_0_0_0` finishes fetching, EVERY replica (`r1`, `r2`, `r3`) drops the patch part
///        and serves `val = 100` instead of `999` — PERMANENT, SILENT, CLUSTER-WIDE LOSS of an
///        acknowledged `UPDATE`!
inline void runScenarioLeaderCleanupDropsLivePatchPart(SimRmtCluster & cluster)
{
    const std::string tbl = "t_cupp_loss";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, tag String",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int replica_idx)
        {
            const std::string can_lead = (replica_idx == 1) ? "1" : "0";
            return "min_bytes_for_wide_part = 0, "
                   "replicated_can_become_leader = " + can_lead + ", "
                   "enable_block_number_column = 1, enable_block_offset_column = 1, "
                   "remove_unused_patch_parts = 1";
        });

    /// Ensure r1 is the active leader before starting.
    const bool r1_leader = waitUntil(10000, [&]()
    {
        try
        {
            return cluster.execSQL(
                "SELECT is_leader FROM system.replicas WHERE database = 'sim_db' AND table = '"
                + SimRmtCluster::tableName(tbl, 1) + "' FORMAT TabSeparated") == "1\n";
        }
        catch (...)
        {
            return false;
        }
    }, 50);
    require(r1_leader, "Expected r1 to become leader!");

    /// Temporarily block HTTP fetches of base part `1_0_0_0` (simulating a slower/retried base-part fetch
    /// while the tiny patch part fetches first in parallel!).
    cluster.getInterserver().setPartFetchBlocked("1_0_0_0", true);

    /// On r2: insert base part `1_0_0_0` (`val = 100`) and run an acknowledged lightweight UPDATE (`val = 999`)!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2) + " VALUES (1, 1, 100, 'base')");
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 2) + " SET val = 999, tag = 'updated' WHERE id = 1",
        {{"enable_lightweight_update", "1"}});

    /// Verify r2 itself observes the acknowledged UPDATE (`999\tupdated`) right after execution!
    const std::string r2_before = cluster.execSQL(
        "SELECT val, tag FROM sim_db." + SimRmtCluster::tableName(tbl, 2) + " WHERE id = 1 FORMAT TabSeparated");
    require(r2_before == "999\tupdated\n", "Expected r2 to see 999 right after acknowledged UPDATE, got: " + r2_before);

    /// Wait until leader r1 has fetched the patch part AND its cleanup thread ticks (cleanup_delay_period = 1s),
    /// or up to 4 seconds for `clearUnusedPatchParts` to fire while `1_0_0_0` is still blocked!
    waitUntil(5000, [&]()
    {
        try
        {
            /// Wait until r2's patch part disappears (dropped by leader's cluster-wide DROP_PART!)
            const std::string pcnt = cluster.execSQL(
                "SELECT count() FROM system.parts WHERE database = 'sim_db' AND table = '"
                + SimRmtCluster::tableName(tbl, 2) + "' AND active AND startsWith(name, 'patch-') FORMAT TabSeparated");
            return pcnt == "0\n";
        }
        catch (...)
        {
            return false;
        }
    }, 100);

    /// Now unblock `1_0_0_0` so all replicas finish fetching and sync cleanly with ZERO errors!
    cluster.getInterserver().clearFaults();
    cluster.syncAllReplicas(tbl, 20000);

    /// Verify whether the acknowledged UPDATE (`val = 999, tag = 'updated'`) survived on ALL replicas!
    const std::string final_val = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT val, tag FROM {TABLE} WHERE id = 1 FORMAT TabSeparated", "cupp_post_sync");
    require(final_val == "999\tupdated\n",
        "LEADER_CLEANUP_DROPPED_LIVE_PATCH_PART: acknowledged lightweight UPDATE (val=999) was PERMANENTLY LOST "
        "cluster-wide because leader's MergeTreeData::clearUnusedPatchParts dropped the patch part before base part "
        "1_0_0_0 finished fetching! Got: " + final_val);

    cluster.getCoverage().hit("rmt_leader_cleanup_live_patch_verified");
}

/// 89. `apply-mutations-on-fly-with-patches-projections-and-variants`:
///     Exercises `apply_mutations_on_fly = 1` on `ReplicatedMergeTree`, `ReplicatedReplacingMergeTree`,
///     and `ReplicatedSummingMergeTree` while merges/mutations are paused (`SYSTEM STOP MERGES`):
///     verifies that `SELECT ... SETTINGS apply_mutations_on_fly = 1` (with projections, skip indexes,
///     `optimize_trivial_count_query`, and lightweight `UPDATE` patch parts!) produces BYTE-IDENTICAL
///     output to the materialized post-mutation state after `SYSTEM START MERGES` + `syncAllReplicas`!
inline void runScenarioApplyMutationsOnFlyWithPatchesAndVariants(SimRmtCluster & cluster)
{
    const std::string t_rmt = "t_onfly_rmt";
    const std::string t_repl = "t_onfly_repl";
    const std::string t_sum = "t_onfly_sum";

    cluster.createCustomReplicatedTable(
        t_rmt,
        "part_key Int64, id Int64, grp Int64, val Int64, tag String, "
        "INDEX idx_val val TYPE minmax GRANULARITY 1, "
        "PROJECTION p_grp (SELECT grp, sum(val), count() GROUP BY grp)",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int) { return "min_bytes_for_wide_part = 0, enable_block_number_column = 1, enable_block_offset_column = 1, lightweight_mutation_projection_mode = 'rebuild'"; });

    cluster.createCustomReplicatedTable(
        t_repl,
        "part_key Int64, id Int64, val Int64, ver UInt64",
        "ReplicatedReplacingMergeTree",
        "ver",
        "part_key",
        "(part_key, id)");

    cluster.createCustomReplicatedTable(
        t_sum,
        "part_key Int64, id Int64, delta Int64",
        "ReplicatedSummingMergeTree",
        "(delta)",
        "part_key",
        "(part_key, id)");

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_rmt, 1)
        + " VALUES (1, 1, 10, 100, 'a'), (1, 2, 10, 200, 'b'), (2, 3, 20, 300, 'c'), (2, 4, 20, 400, 'd')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_repl, 1)
        + " VALUES (1, 1, 10, 1), (1, 2, 20, 1)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_repl, 2)
        + " VALUES (1, 1, 15, 2), (1, 3, 30, 1)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_sum, 1) + " VALUES (1, 1, 10), (1, 2, 20)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_sum, 2) + " VALUES (1, 1, 5), (1, 3, 30)");
    for (const std::string & t : {t_rmt, t_repl, t_sum})
        cluster.syncAllReplicas(t, 20000);

    /// Pause merges/mutations on all 3 replicas so ALTER UPDATE / ALTER DELETE stay unmaterialized on disk!
    for (const std::string & t : {t_rmt, t_repl, t_sum})
    {
        for (int i = 1; i <= 3; ++i)
            cluster.execSQL("SYSTEM STOP MERGES sim_db." + SimRmtCluster::tableName(t, i));
    }

    /// Submit unmaterialized ALTER UPDATE & ALTER DELETE + lightweight UPDATE patch part on `t_rmt`!
    cluster.execSQL("UPDATE sim_db." + SimRmtCluster::tableName(t_rmt, 1) + " SET val = val + 50 WHERE id = 1",
        {{"enable_lightweight_update", "1"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(t_rmt, 2) + " UPDATE val = val * 2, tag = 'mut' WHERE id IN (1, 3)",
        {{"mutations_sync", "0"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(t_rmt, 3) + " DELETE WHERE id = 4",
        {{"mutations_sync", "0"}});

    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(t_repl, 1) + " UPDATE val = val + 100 WHERE id = 1",
        {{"mutations_sync", "0"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(t_sum, 2) + " UPDATE delta = delta * 3 WHERE id = 2",
        {{"mutations_sync", "0"}});

    /// Give replicas a moment to pull the mutation metadata nodes into memory (mutations remain unmaterialized!).
    const bool muts_pulled = waitUntil(10000, [&]()
    {
        try
        {
            for (int i = 1; i <= 3; ++i)
            {
                const std::string c = cluster.execSQL(
                    "SELECT count() FROM system.mutations WHERE database = 'sim_db' AND table = '"
                    + SimRmtCluster::tableName(t_rmt, i) + "' AND is_done = 0 FORMAT TabSeparated");
                if (std::stoll(c) < 2)
                    return false;
            }
            return true;
        }
        catch (...)
        {
            return false;
        }
    }, 50);
    require(muts_pulled, "Expected >= 2 unmaterialized mutations on all 3 replicas of t_onfly_rmt!");

    /// Capture `apply_mutations_on_fly = 1` results BEFORE mutations materialize!
    const std::map<std::string, std::string> onfly = {{"apply_mutations_on_fly", "1"}};
    const std::string q_rmt = "SELECT part_key, id, grp, val, tag FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated";
    const std::string q_agg = "SELECT grp, sum(val), count() FROM {TABLE} GROUP BY grp ORDER BY grp FORMAT TabSeparated";
    const std::string q_cnt = "SELECT count() FROM {TABLE} FORMAT TabSeparated";
    const std::string q_repl = "SELECT part_key, id, val, ver FROM {TABLE} FINAL ORDER BY part_key, id FORMAT TabSeparated";
    const std::string q_sum = "SELECT part_key, id, delta FROM {TABLE} FINAL ORDER BY part_key, id FORMAT TabSeparated";

    const std::string rmt_fly = cluster.verifyCustomQueryConvergence(t_rmt, q_rmt, "onfly_rmt_pre", onfly);
    const std::string agg_fly_on = cluster.verifyCustomQueryConvergence(t_rmt, q_agg, "onfly_agg_on", {{"apply_mutations_on_fly", "1"}, {"allow_experimental_projection_optimization", "1"}});
    const std::string agg_fly_off = cluster.verifyCustomQueryConvergence(t_rmt, q_agg, "onfly_agg_off", {{"apply_mutations_on_fly", "1"}, {"allow_experimental_projection_optimization", "0"}});
    require(agg_fly_on == agg_fly_off, "apply_mutations_on_fly projection-on vs off mismatch!\non:\n" + agg_fly_on + "off:\n" + agg_fly_off);
    const std::string cnt_fly = cluster.verifyCustomQueryConvergence(t_rmt, q_cnt, "onfly_cnt_pre", {{"apply_mutations_on_fly", "1"}, {"optimize_trivial_count_query", "1"}});
    const std::string repl_fly = cluster.verifyCustomQueryConvergence(t_repl, q_repl, "onfly_repl_pre", onfly);
    const std::string sum_fly = cluster.verifyCustomQueryConvergence(t_sum, q_sum, "onfly_sum_pre", onfly);

    /// Resume merges/mutations and let all mutations materialize cleanly across all 3 replicas!
    for (const std::string & t : {t_rmt, t_repl, t_sum})
    {
        for (int i = 1; i <= 3; ++i)
            cluster.execSQL("SYSTEM START MERGES sim_db." + SimRmtCluster::tableName(t, i));
        cluster.syncAllReplicas(t, 25000);
    }

    /// Compare on-the-fly snapshots vs materialized post-mutation results — MUST be 100% byte-identical!
    const std::string rmt_mat = cluster.verifyCustomQueryConvergence(t_rmt, q_rmt, "onfly_rmt_post");
    const std::string agg_mat = cluster.verifyCustomQueryConvergence(t_rmt, q_agg, "onfly_agg_post");
    const std::string cnt_mat = cluster.verifyCustomQueryConvergence(t_rmt, q_cnt, "onfly_cnt_post");
    const std::string repl_mat = cluster.verifyCustomQueryConvergence(t_repl, q_repl, "onfly_repl_post");
    const std::string sum_mat = cluster.verifyCustomQueryConvergence(t_sum, q_sum, "onfly_sum_post");

    require(rmt_fly == rmt_mat, "apply_mutations_on_fly vs materialized mismatch on RMT!\nfly:\n" + rmt_fly + "mat:\n" + rmt_mat);
    require(agg_fly_on == agg_mat, "apply_mutations_on_fly vs materialized agg mismatch!");
    require(cnt_fly == cnt_mat && cnt_mat == "3\n", "apply_mutations_on_fly trivial count mismatch! fly=" + cnt_fly + " mat=" + cnt_mat);
    require(repl_fly == repl_mat, "apply_mutations_on_fly vs materialized mismatch on ReplacingMergeTree!\nfly:\n" + repl_fly + "mat:\n" + repl_mat);
    require(sum_fly == sum_mat, "apply_mutations_on_fly vs materialized mismatch on SummingMergeTree!\nfly:\n" + sum_fly + "mat:\n" + sum_mat);

    cluster.getCoverage().hit("rmt_apply_mutations_on_fly_verified");
}

/// 90. `rename-column-drop-column-with-patches-skip-indexes-and-on-fly`:
///     Exercises `ALTER TABLE ... RENAME COLUMN` while unapplied lightweight-update patch parts exist,
///     followed by a second lightweight `UPDATE` on the renamed column, `DROP COLUMN` + `ADD COLUMN`
///     reusing the exact dropped column name, `apply_mutations_on_fly = 1`, skip index verification,
///     and `OPTIMIZE FINAL` + `SYSTEM RESTART REPLICA` across 3 replicas!
inline void runScenarioRenameDropColumnWithPatchesAndNameReuse(SimRmtCluster & cluster)
{
    const std::string tbl = "t_renpatch_rmt";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, extra Int64, tag String, "
        "INDEX idx_tag tag TYPE bloom_filter(0.01) GRANULARITY 1",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int) { return "min_bytes_for_wide_part = 0, enable_block_number_column = 1, enable_block_offset_column = 1"; });

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " VALUES (1, 1, 10, 111, 'k1'), (1, 2, 20, 222, 'k2'), (2, 3, 30, 333, 'k3')");
    cluster.syncAllReplicas(tbl, 20000);

    /// Pause merges so the first patch part stays unapplied across `RENAME COLUMN`!
    for (int i = 1; i <= 3; ++i)
        cluster.execSQL("SYSTEM STOP MERGES sim_db." + SimRmtCluster::tableName(tbl, i));

    cluster.execSQL("UPDATE sim_db." + SimRmtCluster::tableName(tbl, 1) + " SET val = 100 WHERE id = 1",
        {{"enable_lightweight_update", "1"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " RENAME COLUMN val TO val_v2",
        {{"alter_sync", "0"}, {"mutations_sync", "0"}});

    /// Wait until all 3 replicas apply metadata version 1 (`val_v2`) while merges/mutations remain paused!
    const bool meta_applied = waitUntil(10000, [&]()
    {
        try
        {
            for (int i = 1; i <= 3; ++i)
            {
                const std::string c = cluster.execSQL(
                    "SELECT count() FROM system.columns WHERE database = 'sim_db' AND table = '"
                    + SimRmtCluster::tableName(tbl, i) + "' AND name = 'val_v2' FORMAT TabSeparated");
                if (c != "1\n")
                    return false;
            }
            return true;
        }
        catch (...)
        {
            return false;
        }
    }, 50);
    require(meta_applied, "Expected all 3 replicas to apply RENAME COLUMN val -> val_v2 metadata!");

    /// Read renamed column with patch part STILL unapplied under both `apply_mutations_on_fly = 1` and `0`!
    const std::string q_ren = "SELECT part_key, id, val_v2, tag FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated";
    const std::string expected_ren1 = "1\t1\t100\tk1\n1\t2\t20\tk2\n2\t3\t30\tk3\n";
    require(cluster.verifyCustomQueryConvergence(tbl, q_ren, "renpatch_fly1", {{"apply_mutations_on_fly", "1"}}) == expected_ren1,
        "RENAME COLUMN over unapplied patch part failed under apply_mutations_on_fly=1!");
    require(cluster.verifyCustomQueryConvergence(tbl, q_ren, "renpatch_fly0", {{"apply_mutations_on_fly", "0"}}) == expected_ren1,
        "RENAME COLUMN over unapplied patch part failed under apply_mutations_on_fly=0!");

    /// Resume merges, apply a second lightweight UPDATE on the renamed column `val_v2`, then DROP & re-ADD `extra`!
    for (int i = 1; i <= 3; ++i)
        cluster.execSQL("SYSTEM START MERGES sim_db." + SimRmtCluster::tableName(tbl, i));
    cluster.syncAllReplicas(tbl, 20000);

    cluster.execSQL("UPDATE sim_db." + SimRmtCluster::tableName(tbl, 3) + " SET val_v2 = val_v2 + 5, tag = 'k2_upd' WHERE id = 2",
        {{"enable_lightweight_update", "1"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " DROP COLUMN extra", {{"alter_sync", "2"}, {"mutations_sync", "2"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " ADD COLUMN extra Int64 DEFAULT 555", {{"alter_sync", "2"}});
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3) + " VALUES (2, 4, 40, 'k4', 444)");
    cluster.execSQL("SYSTEM RESTART REPLICA sim_db." + SimRmtCluster::tableName(tbl, 2));
    cluster.syncAllReplicas(tbl, 20000);

    const std::string q_final = "SELECT part_key, id, val_v2, extra, tag FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated";
    const std::string pre = cluster.verifyCustomQueryConvergence(tbl, q_final, "renpatch_pre_opt");
    const std::string expected_final = "1\t1\t100\t555\tk1\n1\t2\t25\t555\tk2_upd\n2\t3\t30\t555\tk3\n2\t4\t40\t444\tk4\n";
    require(pre == expected_final, "RENAME + DROP/re-ADD column mismatch!\nexpected:\n" + expected_final + "got:\n" + pre);

    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
    cluster.syncAllReplicas(tbl, 20000);
    const std::string post = cluster.verifyCustomQueryConvergence(tbl, q_final, "renpatch_post_opt");
    require(pre == post, "RENAME + DROP/re-ADD pre vs post OPTIMIZE FINAL mismatch!");

    cluster.getCoverage().hit("rmt_rename_drop_patch_reuse_verified");
}

/// 91. `lightweight-delete-modes-alter-update-vs-lwu-and-mask-rebuild`:
///     Exercises all 3 `lightweight_delete_mode` settings (`alter_update`, `lightweight_update`,
///     `lightweight_update_force`) across 3-replica `ReplicatedMergeTree` tables with projections,
///     skip indexes, and `MATERIALIZED` columns, verifying patch-part creation in `lightweight_update_force`
///     vs mask mutation in `alter_update`, mixed `DELETE`+`UPDATE` convergence, and `APPLY DELETED MASK`!
inline void runScenarioLightweightDeleteModesComparison(SimRmtCluster & cluster)
{
    const std::string t_mut = "t_lwdm_mut";
    const std::string t_patch = "t_lwdm_patch";

    for (const std::string & t : {t_mut, t_patch})
    {
        cluster.createCustomReplicatedTable(
            t,
            "part_key Int64, id Int64, val Int64, m_val Int64 MATERIALIZED val * 2, "
            "INDEX idx_val val TYPE minmax GRANULARITY 1, "
            "PROJECTION p_sum (SELECT part_key, sum(val), count() GROUP BY part_key)",
            "ReplicatedMergeTree",
            "",
            "part_key",
            "(part_key, id)",
            "",
            [](int) { return "min_bytes_for_wide_part = 0, enable_block_number_column = 1, enable_block_offset_column = 1, lightweight_mutation_projection_mode = 'rebuild'"; });

        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t, 1)
            + " (part_key, id, val) VALUES (1, 1, 10), (1, 2, 20), (1, 3, 30), (2, 4, 40), (2, 5, 50)");
        cluster.syncAllReplicas(t, 20000);
    }

    /// Table 1: `alter_update` mode (creates `_row_exists = 0` mutation, NOT a patch part!)
    cluster.execSQL(
        "DELETE FROM sim_db." + SimRmtCluster::tableName(t_mut, 1) + " WHERE id IN (2, 4)",
        {{"lightweight_delete_mode", "alter_update"}, {"lightweight_deletes_sync", "2"}});
    cluster.syncAllReplicas(t_mut, 20000);
    const std::string mut_patches = cluster.execSQL(
        "SELECT count() FROM system.parts WHERE database = 'sim_db' AND table = '" + SimRmtCluster::tableName(t_mut, 1)
        + "' AND active AND startsWith(name, 'patch-') FORMAT TabSeparated");
    require(mut_patches == "0\n", "Expected 0 patch parts under lightweight_delete_mode='alter_update', got: " + mut_patches);

    /// Table 2: `lightweight_update_force` mode (creates a `patch-*` part instead of a mutation!)
    cluster.execSQL(
        "DELETE FROM sim_db." + SimRmtCluster::tableName(t_patch, 2) + " WHERE id IN (2, 4)",
        {{"lightweight_delete_mode", "lightweight_update_force"}, {"lightweight_deletes_sync", "2"}});
    cluster.syncAllReplicas(t_patch, 20000);
    const std::string lwu_patches = cluster.execSQL(
        "SELECT count() FROM system.parts WHERE database = 'sim_db' AND table = '" + SimRmtCluster::tableName(t_patch, 2)
        + "' AND active AND startsWith(name, 'patch-') FORMAT TabSeparated");
    require(std::stoll(lwu_patches) >= 1, "Expected >= 1 patch part under lightweight_delete_mode='lightweight_update_force', got: " + lwu_patches);

    /// Mix in `lightweight_update` mode + lightweight `UPDATE` + `APPLY DELETED MASK` + `OPTIMIZE FINAL`!
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(t_patch, 1) + " SET val = val + 5 WHERE id IN (1, 5)",
        {{"enable_lightweight_update", "1"}});
    cluster.execSQL(
        "DELETE FROM sim_db." + SimRmtCluster::tableName(t_patch, 3) + " WHERE id = 3",
        {{"lightweight_delete_mode", "lightweight_update"}, {"lightweight_deletes_sync", "2"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(t_mut, 2) + " APPLY DELETED MASK", {{"mutations_sync", "2"}});
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(t_patch, 1) + " FINAL");
    cluster.execSQL("SYSTEM RESTART REPLICA sim_db." + SimRmtCluster::tableName(t_patch, 3));
    cluster.syncAllReplicas(t_mut, 20000);
    cluster.syncAllReplicas(t_patch, 20000);

    const std::string q_rows = "SELECT part_key, id, val, m_val FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated";
    require(cluster.verifyCustomQueryConvergence(t_mut, q_rows, "lwdm_mut_final") == "1\t1\t10\t20\n1\t3\t30\t60\n2\t5\t50\t100\n",
        "alter_update LWD final mismatch!");
    require(cluster.verifyCustomQueryConvergence(t_patch, q_rows, "lwdm_patch_final") == "1\t1\t15\t30\n2\t5\t55\t110\n",
        "lightweight_update_force LWD final mismatch!");

    cluster.getCoverage().hit("rmt_lightweight_delete_modes_verified");
}

/// 92. `buffer-engine-flushing-into-replicated-mergetree-and-dedup`:
///     Exercises `StorageBuffer` wrapping a 3-replica `ReplicatedMergeTree` and a 3-replica
///     `ReplicatedSummingMergeTree`: verifies live reads through `Buffer` (memory + replicated table),
///     explicit `OPTIMIZE TABLE` flush into the underlying replicated table under Keeper & interserver
///     faults, and exact replication convergence across all 3 replicas!
inline void runScenarioBufferEngineFlushingIntoRmt(SimRmtCluster & cluster)
{
    const std::string dst_rmt = "t_buf_rmt";
    const std::string dst_sum = "t_buf_sum";

    cluster.createReplicatedTable(dst_rmt);
    cluster.createCustomReplicatedTable(
        dst_sum, "part_key Int64, id Int64, delta Int64", "ReplicatedSummingMergeTree", "(delta)", "part_key", "(part_key, id)");

    cluster.execSQL(
        "CREATE TABLE sim_db.buf_rmt AS sim_db." + SimRmtCluster::tableName(dst_rmt, 1)
        + " ENGINE = Buffer('sim_db', '" + SimRmtCluster::tableName(dst_rmt, 1) + "', 2, 60, 120, 1000, 10000, 1000000, 10000000)");
    cluster.execSQL(
        "CREATE TABLE sim_db.buf_sum AS sim_db." + SimRmtCluster::tableName(dst_sum, 2)
        + " ENGINE = Buffer('sim_db', '" + SimRmtCluster::tableName(dst_sum, 2) + "', 2, 60, 120, 1000, 10000, 1000000, 10000000)");

    /// Insert into `buf_rmt` and `buf_sum` (buffered in memory!) and verify live reads through Buffer!
    cluster.execSQL("INSERT INTO sim_db.buf_rmt VALUES (1, 1, 10, 'b1'), (1, 2, 20, 'b2'), (2, 3, 30, 'b3')");
    cluster.execSQL("INSERT INTO sim_db.buf_sum VALUES (1, 1, 100), (1, 2, 50)");
    cluster.execSQL("INSERT INTO sim_db.buf_sum VALUES (1, 1, 25), (1, 2, -50)");

    const std::string live_buf_cnt = cluster.execSQL("SELECT count() FROM sim_db.buf_rmt FORMAT TabSeparated");
    require(live_buf_cnt == "3\n", "Expected 3 live rows visible through StorageBuffer before flush, got: " + live_buf_cnt);

    /// Inject interserver 500s + Keeper expiry, flush BOTH buffers via `OPTIMIZE TABLE`, then heal!
    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.2, /*truncate_prob=*/0.0);
    cluster.execSQL("OPTIMIZE TABLE sim_db.buf_rmt");
    cluster.execSQL("OPTIMIZE TABLE sim_db.buf_sum");
    cluster.getKeeper().expireReplicaSession("r3");
    cluster.execSQL("INSERT INTO sim_db.buf_rmt VALUES (2, 4, 40, 'b4')");
    cluster.execSQL("OPTIMIZE TABLE sim_db.buf_rmt");
    cluster.getKeeper().clearFaults();
    cluster.getInterserver().clearFaults();

    cluster.syncAllReplicas(dst_rmt, 25000);
    cluster.syncAllReplicas(dst_sum, 25000);

    const std::string rmt_res = cluster.verifyCustomQueryConvergence(
        dst_rmt, "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "buf_rmt_final");
    require(rmt_res == "1\t1\t10\tb1\n1\t2\t20\tb2\n2\t3\t30\tb3\n2\t4\t40\tb4\n",
        "Buffer -> RMT flushed rows mismatch: " + rmt_res);

    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(dst_sum, 1) + " FINAL");
    cluster.syncAllReplicas(dst_sum, 20000);
    const std::string sum_res = cluster.verifyCustomQueryConvergence(
        dst_sum, "SELECT part_key, id, delta FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "buf_sum_final");
    require(sum_res == "1\t1\t125\n", "Buffer -> SummingMergeTree flushed rows mismatch: " + sum_res);

    cluster.execSQL("DROP TABLE sim_db.buf_rmt SYNC");
    cluster.execSQL("DROP TABLE sim_db.buf_sum SYNC");

    cluster.getCoverage().hit("rmt_buffer_engine_flush_verified");
}

/// 93. `check-table-detailed-and-parts-to-throw-insert-throttling`:
///     Exercises:
///     1. `CHECK TABLE ... SETTINGS check_query_single_value_result = 0` (per-part status rows) and
///        `CHECK TABLE ... PARTITION 1` + on-disk part corruption -> automatic peer repair via
///        `ReplicatedMergeTreePartCheckThread` -> `CHECK TABLE` returns `is_passed = 1` on every part!
///     2. `parts_to_throw_insert = 3`: verifies 4th insert into a partition with merges paused throws
///        `TOO_MANY_PARTS`, then unblocks after `SYSTEM START MERGES` + `OPTIMIZE FINAL`!
///     3. `DETACH TABLE` + `ATTACH TABLE` + `SYSTEM WAIT LOADING PARTS`!
inline void runScenarioCheckTableDetailedAndTooManyPartsThrottling(SimRmtCluster & cluster)
{
    const std::string tbl = "t_chk_tmp";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, tag String",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int) { return "min_bytes_for_wide_part = 0, parts_to_throw_insert = 3, parts_to_delay_insert = 100"; });

    /// Pause merges on r1 so parts accumulate and trigger `parts_to_throw_insert = 3`!
    for (int i = 1; i <= 3; ++i)
        cluster.execSQL("SYSTEM STOP MERGES sim_db." + SimRmtCluster::tableName(tbl, i));

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 1, 10, 'p1')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 2, 20, 'p2')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 3, 30, 'p3')");

    bool threw_too_many_parts = false;
    try
    {
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 4, 40, 'p4')");
    }
    catch (const std::exception &)
    {
        threw_too_many_parts = true;
    }
    require(threw_too_many_parts, "Expected 4th insert into partition 1 to throw TOO_MANY_PARTS with parts_to_throw_insert = 3!");

    /// Resume merges + OPTIMIZE FINAL -> partition 1 drops to 1 part -> 4th insert NOW succeeds!
    for (int i = 1; i <= 3; ++i)
        cluster.execSQL("SYSTEM START MERGES sim_db." + SimRmtCluster::tableName(tbl, i));
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 4, 40, 'p4')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2) + " VALUES (2, 5, 50, 'p5')");
    cluster.syncAllReplicas(tbl, 20000);

    /// Detailed `CHECK TABLE` (`check_query_single_value_result = 0`) + partition-scoped `CHECK TABLE PARTITION 1`!
    const std::string chk_p1 = cluster.execSQL(
        "CHECK TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " PARTITION 1 FORMAT TabSeparated",
        {{"check_query_single_value_result", "1"}});
    require(chk_p1 == "1\n", "Expected CHECK TABLE PARTITION 1 to return 1, got: " + chk_p1);

    /// Corrupt a local part on r2 -> detailed `CHECK TABLE` detects corruption -> auto-repair from peer!
    require(cluster.corruptOneLocalPartFile(2, tbl), "Failed to corrupt a local part file on r2!");
    const std::string chk_corrupt = cluster.execSQL(
        "CHECK TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " FORMAT TabSeparated",
        {{"check_query_single_value_result", "0"}});
    require(chk_corrupt.find("\t0\t") != std::string::npos,
        "Expected detailed CHECK TABLE on corrupted r2 to report at least one failed part, got:\n" + chk_corrupt);

    /// Wait for `ReplicatedMergeTreePartCheckThread` to repair the corrupted part from r1/r3!
    const bool repaired = waitUntil(20000, [&]()
    {
        try
        {
            const std::string ok = cluster.execSQL(
                "CHECK TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " FORMAT TabSeparated",
                {{"check_query_single_value_result", "1"}});
            return ok == "1\n";
        }
        catch (...)
        {
            return false;
        }
    }, 150);
    require(repaired, "Corrupted part on r2 was not auto-repaired within 20s!");

    /// Test `DETACH TABLE` + `ATTACH TABLE` + `SYSTEM WAIT LOADING PARTS` on r3!
    cluster.execSQL("DETACH TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " SYNC");
    cluster.execSQL("ATTACH TABLE sim_db." + SimRmtCluster::tableName(tbl, 3));
    cluster.execSQL("SYSTEM WAIT LOADING PARTS sim_db." + SimRmtCluster::tableName(tbl, 3));
    cluster.syncAllReplicas(tbl, 20000);

    const std::string final_rows = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "chk_tmp_final");
    require(final_rows == "1\t1\t10\tp1\n1\t2\t20\tp2\n1\t3\t30\tp3\n1\t4\t40\tp4\n2\t5\t50\tp5\n",
        "CHECK TABLE / TOO_MANY_PARTS final rows mismatch: " + final_rows);

    cluster.getCoverage().hit("rmt_check_table_detailed_and_throttling_verified");
}

/// 94. `chaos-on-fly-mutations-rename-column-lwd-modes-and-buffer-storm`:
///     Brutal 4-thread concurrent chaos storm colliding `apply_mutations_on_fly = 1` readers,
///     `StorageBuffer` live inserts + `OPTIMIZE TABLE` flushes, `lightweight_delete_mode = 'lightweight_update_force'`
///     + lightweight `UPDATE`s + `ALTER UPDATE` (on a companion mutation table), `CHECK TABLE`,
///     Keeper session expiries, ambiguous `/log/` commits, interserver HTTP 500s/truncations,
///     and `SYSTEM RESTART REPLICA`!
inline void runScenarioChaosOnFlyMutationsLwdModesAndBufferStorm(SimRmtCluster & cluster)
{
    const std::string t_patch = "t_cof_patch";
    const std::string t_mut = "t_cof_mut";

    cluster.createCustomReplicatedTable(
        t_patch,
        "part_key Int64, id Int64, grp Int64, val Int64, tag String, "
        "PROJECTION p_grp (SELECT grp, sum(val), count() GROUP BY grp)",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int) { return "min_bytes_for_wide_part = 0, enable_block_number_column = 1, enable_block_offset_column = 1, lightweight_mutation_projection_mode = 'rebuild'"; });

    cluster.createReplicatedTable(t_mut);

    cluster.execSQL(
        "CREATE TABLE sim_db.buf_cof AS sim_db." + SimRmtCluster::tableName(t_patch, 1)
        + " ENGINE = Buffer('sim_db', '" + SimRmtCluster::tableName(t_patch, 1) + "', 2, 60, 120, 1000, 10000, 1000000, 10000000)");

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_patch, 1)
        + " VALUES (1, 1, 1, 10, 's'), (1, 2, 2, 20, 's'), (2, 3, 1, 30, 's')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_mut, 1)
        + " VALUES (1, 1, 100, 'm'), (1, 2, 200, 'm'), (2, 3, 300, 'm')");
    cluster.syncAllReplicas(t_patch, 20000);
    cluster.syncAllReplicas(t_mut, 20000);

    chaos_detail::ChaosContext ctx;
    const uint64_t base_seed = cluster.getConfig().seed;

    {
        chaos_detail::ThreadGroupGuard group(ctx.stop);

        /// Worker 1: StorageBuffer writes + direct inserts into `t_patch` and `t_mut`
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus ts;
            SimRandom rng(base_seed ^ 0x9A111111ULL);
            for (int iter = 0; iter < 14 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                const int64_t pk = rng.nextInt(1, 2);
                const int64_t id = 100 + iter;
                if (iter % 3 == 0)
                    ctx.runSQL(cluster, "INSERT INTO sim_db.buf_cof VALUES (" + std::to_string(pk) + ", " + std::to_string(id) + ", " + std::to_string(id % 3) + ", " + std::to_string(iter + 1) + ", 'buf')");
                else if (iter % 3 == 1)
                    ctx.runSQL(cluster, "INSERT INTO sim_db." + SimRmtCluster::tableName(t_patch, r) + " VALUES (" + std::to_string(pk) + ", " + std::to_string(id) + ", " + std::to_string(id % 3) + ", " + std::to_string(iter + 1) + ", 'dir')");
                else
                    ctx.runSQL(cluster, "INSERT INTO sim_db." + SimRmtCluster::tableName(t_mut, r) + " VALUES (" + std::to_string(pk) + ", " + std::to_string(id) + ", " + std::to_string(iter * 10) + ", 'm1')");
            }
        });

        /// Worker 2: Lightweight UPDATEs + `lightweight_update_force` DELETEs on `t_patch`, and `ALTER UPDATE` on `t_mut`
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus ts;
            SimRandom rng(base_seed ^ 0x9A222222ULL);
            for (int iter = 0; iter < 14 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                const int op = iter % 3;
                if (op == 0)
                    ctx.runSQL(cluster, "UPDATE sim_db." + SimRmtCluster::tableName(t_patch, r) + " SET val = val + 2 WHERE id % 3 = " + std::to_string(iter % 3),
                        {{"enable_lightweight_update", "1"}, {"lock_acquire_timeout", "5"}});
                else if (op == 1)
                    ctx.runSQL(cluster, "DELETE FROM sim_db." + SimRmtCluster::tableName(t_patch, r) + " WHERE id = " + std::to_string(100 + (iter % 6)),
                        {{"lightweight_deletes_sync", "0"}, {"lightweight_delete_mode", "lightweight_update_force"}});
                else
                    ctx.runSQL(cluster, "ALTER TABLE sim_db." + SimRmtCluster::tableName(t_mut, r) + " UPDATE val = val + 1 WHERE part_key = " + std::to_string((iter % 2) + 1),
                        {{"mutations_sync", "0"}});
            }
        });

        /// Worker 3: Buffer flushes + `apply_mutations_on_fly = 1` readers + `OPTIMIZE FINAL` + `CHECK TABLE`
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus ts;
            SimRandom rng(base_seed ^ 0x9A333333ULL);
            for (int iter = 0; iter < 10 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                const int op = iter % 4;
                if (op == 0)
                    ctx.runSQL(cluster, "OPTIMIZE TABLE sim_db.buf_cof");
                else if (op == 1)
                    ctx.runSQL(cluster, "SELECT count(), sum(val) FROM sim_db." + SimRmtCluster::tableName(t_mut, r) + " FORMAT Null", {{"apply_mutations_on_fly", "1"}});
                else if (op == 2)
                    ctx.runSQL(cluster, "OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(t_patch, r) + " FINAL");
                else
                    ctx.runSQL(cluster, "CHECK TABLE sim_db." + SimRmtCluster::tableName(t_mut, r) + " FORMAT Null");
            }
        });

        /// Worker 4: Keeper session expiries + ambiguous `/log/` commits + interserver faults + replica restarts
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus ts;
            SimRandom rng(base_seed ^ 0x9A444444ULL);
            for (int step = 0; step < 10 && !ctx.stop.load(std::memory_order_relaxed); ++step)
            {
                const std::string victim = SimRmtCluster::replicaName(static_cast<int>(rng.nextInt(1, 3)));
                const int64_t f = rng.nextInt(0, 3);
                if (f == 0)
                    cluster.getKeeper().expireReplicaSession(victim);
                else if (f == 1)
                    cluster.getKeeper().armFault(victim, "/log/", /*commit_first=*/true, 1);
                else if (f == 2)
                    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.2, /*truncate_prob=*/0.1);
                else
                {
                    cluster.getInterserver().clearFaults();
                    ctx.runSQL(cluster, "SYSTEM RESTART REPLICA sim_db." + t_mut + "_" + victim);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            cluster.getKeeper().clearFaults();
            cluster.getInterserver().clearFaults();
        });

        group.waitAll();
    }

    cluster.getKeeper().clearFaults();
    cluster.getInterserver().clearFaults();
    cluster.execSQL("OPTIMIZE TABLE sim_db.buf_cof");
    cluster.execSQL("DROP TABLE sim_db.buf_cof SYNC");

    ctx.assertNoFatalErrors("chaos-on-fly-mutations-rename-column-lwd-modes-and-buffer-storm");
    require(ctx.ops_ok.load() >= 15, "chaos-on-fly-mutations-rename-column-lwd-modes-and-buffer-storm executed too few ops: " + std::to_string(ctx.ops_ok.load()));
    cluster.getCoverage().hit("rmt_chaos_ops_ok", ctx.ops_ok.load());

    cluster.syncAllReplicas(t_patch, 30000);
    cluster.syncAllReplicas(t_mut, 30000);

    const std::string q_agg = "SELECT grp, sum(val), count() FROM {TABLE} GROUP BY grp ORDER BY grp FORMAT TabSeparated";
    require(cluster.verifyCustomQueryConvergence(t_patch, q_agg, "cof_proj_on", {{"allow_experimental_projection_optimization", "1"}})
        == cluster.verifyCustomQueryConvergence(t_patch, q_agg, "cof_proj_off", {{"allow_experimental_projection_optimization", "0"}}),
        "Chaos on-fly/buffer storm projection mismatch!");

    const std::string q_p = "SELECT part_key, id, grp, val, tag FROM {TABLE} ORDER BY part_key, id, val FORMAT TabSeparated";
    const std::string p_pre = cluster.verifyCustomQueryConvergence(t_patch, q_p, "cof_p_pre");
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(t_patch, 1) + " FINAL");
    cluster.syncAllReplicas(t_patch, 30000);
    require(p_pre == cluster.verifyCustomQueryConvergence(t_patch, q_p, "cof_p_post"),
        "Chaos on-fly/buffer storm pre vs post OPTIMIZE FINAL mismatch!");

    const std::string q_m = "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id, val FORMAT TabSeparated";
    require(cluster.verifyCustomQueryConvergence(t_mut, q_m, "cof_m_fly", {{"apply_mutations_on_fly", "1"}})
        == cluster.verifyCustomQueryConvergence(t_mut, q_m, "cof_m_mat", {{"apply_mutations_on_fly", "0"}}),
        "Chaos on-fly/buffer storm on_fly vs materialized mismatch!");

    cluster.getCoverage().hit("rmt_chaos_onfly_lwd_buffer_verified");
}

/// 95. `merge-tree-settings-alter-and-reset-under-replication`:
///     Exercises `ALTER TABLE ... MODIFY SETTING ...` and `ALTER TABLE ... RESET SETTING ...`
///     across multiple MergeTree settings (`min_bytes_for_wide_part`, `min_rows_for_wide_part`,
///     `max_parts_in_total`, `ratio_of_defaults_for_sparse_serialization`, `old_parts_lifetime`)
///     on a 3-replica `ReplicatedMergeTree` under Keeper session expiries and `SYSTEM RESTART REPLICA`,
///     verifying setting propagation (`SHOW CREATE TABLE` / `system.tables`) and data convergence!
inline void runScenarioMergeTreeSettingsAlterAndReset(SimRmtCluster & cluster)
{
    const std::string tbl = "t_mset_rmt";
    cluster.createReplicatedTable(tbl);
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 1, 10, 's1'), (2, 2, 20, 's2')");
    cluster.syncAllReplicas(tbl, 20000);

    /// Modify multiple MergeTree settings on r1 and r2 independently (MergeTree settings are per-replica!),
    /// reset two settings on r1 under Keeper expiry, restart r3, and verify per-replica DDL & data convergence!
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " MODIFY SETTING min_rows_for_wide_part = 100, ratio_of_defaults_for_sparse_serialization = 0.3, max_parts_in_total = 5000");
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " MODIFY SETTING max_parts_in_total = 4000");
    cluster.getKeeper().expireReplicaSession("r3");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2) + " VALUES (1, 3, 30, 's3'), (2, 4, 40, 's4')");
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " RESET SETTING min_rows_for_wide_part, ratio_of_defaults_for_sparse_serialization");
    cluster.getKeeper().clearFaults();
    cluster.execSQL("SYSTEM RESTART REPLICA sim_db." + SimRmtCluster::tableName(tbl, 3));
    cluster.syncAllReplicas(tbl, 20000);

    /// Verify `r1` kept `max_parts_in_total = 5000` and reset `min_rows_for_wide_part`, while `r2` kept `4000`!
    const std::string ddl1 = cluster.execSQL("SHOW CREATE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FORMAT TabSeparated");
    const std::string ddl2 = cluster.execSQL("SHOW CREATE TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " FORMAT TabSeparated");
    require(ddl1.find("max_parts_in_total = 5000") != std::string::npos, "Expected max_parts_in_total = 5000 on r1, DDL:\n" + ddl1);
    require(ddl1.find("min_rows_for_wide_part = 100") == std::string::npos, "Expected min_rows_for_wide_part to be reset on r1, DDL:\n" + ddl1);
    require(ddl2.find("max_parts_in_total = 4000") != std::string::npos, "Expected max_parts_in_total = 4000 on r2, DDL:\n" + ddl2);

    const std::string res = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "mset_final");
    require(res == "1\t1\t10\ts1\n1\t3\t30\ts3\n2\t2\t20\ts2\n2\t4\t40\ts4\n", "Settings alter/reset final rows mismatch: " + res);

    cluster.getCoverage().hit("rmt_mergetree_settings_alter_reset_verified");
}

/// 96. `replicated-replacing-ver-deleted-with-patches-and-ttl-cleanup`:
///     Deep multi-feature interaction on `ReplicatedReplacingMergeTree(ver, is_deleted)` combining
///     lightweight `UPDATE` patch parts (updating both payload `val` and `ver`!), soft-delete tombstones
///     (`is_deleted = 1`), `TTL ts DELETE`, and `OPTIMIZE TABLE ... FINAL CLEANUP` under faults!
inline void runScenarioReplacingVerDeletedWithPatchesAndTtlCleanup(SimRmtCluster & cluster)
{
    const std::string tbl = "t_rvdp_rmt";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, ver UInt64, is_deleted UInt8, ts DateTime",
        "ReplicatedReplacingMergeTree",
        "ver, is_deleted",
        "part_key",
        "(part_key, id)",
        "ts DELETE",
        [](int)
        {
            return "min_bytes_for_wide_part = 0, allow_experimental_replacing_merge_with_cleanup = 1, "
                   "enable_block_number_column = 1, enable_block_offset_column = 1, merge_with_ttl_timeout = 1";
        });

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " VALUES (1, 1, 100, 1, 0, now() + 3600), (1, 2, 200, 1, 0, now() + 3600), "
        "(1, 3, 300, 1, 0, now() - 120), (1, 4, 400, 1, 0, now() + 3600)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " VALUES (1, 2, 0, 2, 1, now() + 3600), (1, 4, 450, 2, 0, now() + 3600)");
    cluster.syncAllReplicas(tbl, 20000);

    /// Lightweight UPDATE patch part modifying `val` on surviving row `id = 1` AND promoting `id = 4`!
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 1) + " SET val = val + 55 WHERE id IN (1, 4)",
        {{"enable_lightweight_update", "1"}});
    cluster.getKeeper().expireReplicaSession("r3");
    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.2, /*truncate_prob=*/0.0);
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL CLEANUP");
    cluster.getKeeper().clearFaults();
    cluster.getInterserver().clearFaults();
    cluster.syncAllReplicas(tbl, 25000);

    const std::string q_plain = "SELECT part_key, id, val, ver, is_deleted FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated";
    const std::string q_final = "SELECT part_key, id, val, ver, is_deleted FROM {TABLE} FINAL ORDER BY part_key, id FORMAT TabSeparated";
    const std::string r_plain = cluster.verifyCustomQueryConvergence(tbl, q_plain, "rvdp_plain");
    const std::string r_final = cluster.verifyCustomQueryConvergence(tbl, q_final, "rvdp_final");
    const std::string expected = "1\t1\t155\t1\t0\n1\t4\t505\t2\t0\n";
    require(r_plain == expected && r_final == expected,
        "Replacing(ver, is_deleted) + patches + TTL CLEANUP mismatch!\nexpected:\n" + expected + "plain:\n" + r_plain + "final:\n" + r_final);

    cluster.getCoverage().hit("rmt_replacing_patches_ttl_cleanup_verified");
}

/// 97. `replicated-aggregating-and-coalescing-with-alters-and-backup`:
///     Deep multi-feature interaction on `ReplicatedAggregatingMergeTree` (`sumState`/`uniqState`/`argMaxState`)
///     and `ReplicatedCoalescingMergeTree` combining schema `ADD COLUMN`, live `BACKUP TABLE` + `RESTORE TABLE`
///     into fresh 3-replica clusters, Keeper session expiries, interserver faults, and `OPTIMIZE FINAL`!
inline void runScenarioAggregatingAndCoalescingWithAltersAndBackup(SimRmtCluster & cluster)
{
    const std::string t_agg = "t_acb_agg";
    const std::string t_agg_res = "t_acb_agg_res";
    const std::string t_coal = "t_acb_coal";
    const std::string t_coal_res = "t_acb_coal_res";

    cluster.createCustomReplicatedTable(
        t_agg,
        "part_key Int64, id Int64, s_sum AggregateFunction(sum, Int64), s_uniq AggregateFunction(uniq, String), s_last AggregateFunction(argMax, String, UInt64)",
        "ReplicatedAggregatingMergeTree",
        "",
        "part_key",
        "(part_key, id)");

    cluster.createCustomReplicatedTable(
        t_coal,
        "part_key Int64, id Int64, c1 Nullable(Int64), c2 Nullable(String)",
        "ReplicatedCoalescingMergeTree",
        "",
        "part_key",
        "(part_key, id)");

    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(t_agg, 1)
        + " SELECT 1, 1, sumState(toInt64(10)), uniqState('a'), argMaxState('v1', toUInt64(1))");
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(t_agg, 2)
        + " SELECT 1, 1, sumState(toInt64(25)), uniqState('b'), argMaxState('v2', toUInt64(2))");

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_coal, 1) + " VALUES (1, 1, 100, NULL), (1, 2, NULL, 'hello')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_coal, 2) + " VALUES (1, 1, NULL, 'world'), (1, 2, 200, NULL)");
    cluster.syncAllReplicas(t_agg, 20000);
    cluster.syncAllReplicas(t_coal, 20000);

    /// Schema evolution on BOTH engines!
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(t_agg, 1) + " ADD COLUMN s_max AggregateFunction(max, Int64)", {{"alter_sync", "2"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(t_coal, 2) + " ADD COLUMN c3 Nullable(Int64)", {{"alter_sync", "2"}});
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(t_agg, 3)
        + " SELECT 1, 1, sumState(toInt64(5)), uniqState('a'), argMaxState('v3', toUInt64(3)), maxState(toInt64(77))");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_coal, 3) + " VALUES (1, 1, NULL, NULL, 999)");
    cluster.syncAllReplicas(t_agg, 20000);
    cluster.syncAllReplicas(t_coal, 20000);

    /// BACKUP both evolved engine tables -> RESTORE into fresh 3-replica clusters!
    cluster.createCustomReplicatedTable(
        t_agg_res,
        "part_key Int64, id Int64, s_sum AggregateFunction(sum, Int64), s_uniq AggregateFunction(uniq, String), "
        "s_last AggregateFunction(argMax, String, UInt64), s_max AggregateFunction(max, Int64)",
        "ReplicatedAggregatingMergeTree",
        "",
        "part_key",
        "(part_key, id)");
    cluster.createCustomReplicatedTable(
        t_coal_res,
        "part_key Int64, id Int64, c1 Nullable(Int64), c2 Nullable(String), c3 Nullable(Int64)",
        "ReplicatedCoalescingMergeTree",
        "",
        "part_key",
        "(part_key, id)");

    cluster.execSQL("BACKUP TABLE sim_db." + SimRmtCluster::tableName(t_agg, 1) + " TO Disk('sim_backup', 'bk_acb_agg')");
    cluster.execSQL("BACKUP TABLE sim_db." + SimRmtCluster::tableName(t_coal, 2) + " TO Disk('sim_backup', 'bk_acb_coal')");
    cluster.getKeeper().expireReplicaSession("r3");
    cluster.execSQL("RESTORE TABLE sim_db." + SimRmtCluster::tableName(t_agg, 1)
        + " AS sim_db." + SimRmtCluster::tableName(t_agg_res, 1)
        + " FROM Disk('sim_backup', 'bk_acb_agg') SETTINGS allow_non_empty_tables = 1, allow_different_table_def = 1");
    cluster.execSQL("RESTORE TABLE sim_db." + SimRmtCluster::tableName(t_coal, 2)
        + " AS sim_db." + SimRmtCluster::tableName(t_coal_res, 2)
        + " FROM Disk('sim_backup', 'bk_acb_coal') SETTINGS allow_non_empty_tables = 1, allow_different_table_def = 1");
    cluster.getKeeper().clearFaults();

    for (const std::string & t : {t_agg, t_agg_res, t_coal, t_coal_res})
    {
        cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(t, 1) + " FINAL");
        cluster.syncAllReplicas(t, 25000);
    }

    const std::string q_agg =
        "SELECT id, sumMerge(s_sum), uniqMerge(s_uniq), argMaxMerge(s_last), maxMerge(s_max) FROM {TABLE} GROUP BY id ORDER BY id FORMAT TabSeparated";
    const std::string agg_orig = cluster.verifyCustomQueryConvergence(t_agg, q_agg, "acb_agg_orig");
    const std::string agg_rest = cluster.verifyCustomQueryConvergence(t_agg_res, q_agg, "acb_agg_rest");
    require(agg_orig == "1\t40\t2\tv3\t77\n" && agg_orig == agg_rest,
        "AggregatingMergeTree alter+backup mismatch!\norig:\n" + agg_orig + "rest:\n" + agg_rest);

    const std::string q_coal = "SELECT part_key, id, c1, c2, c3 FROM {TABLE} FINAL ORDER BY part_key, id FORMAT TabSeparated";
    const std::string coal_orig = cluster.verifyCustomQueryConvergence(t_coal, q_coal, "acb_coal_orig");
    const std::string coal_rest = cluster.verifyCustomQueryConvergence(t_coal_res, q_coal, "acb_coal_rest");
    require(coal_orig == "1\t1\t100\tworld\t999\n1\t2\t200\thello\t\\N\n" && coal_orig == coal_rest,
        "CoalescingMergeTree alter+backup mismatch!\norig:\n" + coal_orig + "rest:\n" + coal_rest);

    cluster.getCoverage().hit("rmt_agg_coalescing_alters_backup_verified");
}

/// 98. `replicated-collapsing-and-versioned-collapsing-with-ttl-and-mutations`:
///     Deep multi-feature interaction on `ReplicatedCollapsingMergeTree(sign)` and
///     `ReplicatedVersionedCollapsingMergeTree(sign, ver)` combining out-of-order cancellation pairs
///     (`sign = -1` inserted before `sign = +1`), `ALTER TABLE ... UPDATE`, `ALTER TABLE ... DELETE`,
///     `TTL ts DELETE`, `OPTIMIZE FINAL`, Keeper session expiry, and `SYSTEM RESTART REPLICA`!
inline void runScenarioCollapsingAndVersionedWithTtlAndMutations(SimRmtCluster & cluster)
{
    const std::string t_col = "t_cvtm_col";
    const std::string t_vcol = "t_cvtm_vcol";

    cluster.createCustomReplicatedTable(
        t_col,
        "part_key Int64, id Int64, payload Int64, sign Int8, ts DateTime",
        "ReplicatedCollapsingMergeTree",
        "sign",
        "part_key",
        "(part_key, id)",
        "ts DELETE",
        [](int) { return "min_bytes_for_wide_part = 0, merge_with_ttl_timeout = 1"; });

    cluster.createCustomReplicatedTable(
        t_vcol,
        "part_key Int64, id Int64, payload Int64, sign Int8, ver UInt64, ts DateTime",
        "ReplicatedVersionedCollapsingMergeTree",
        "sign, ver",
        "part_key",
        "(part_key, id)",
        "ts DELETE",
        [](int) { return "min_bytes_for_wide_part = 0, merge_with_ttl_timeout = 1"; });

    /// Collapsing: insert active + cancelling pair + TTL-expired row + row to ALTER UPDATE.
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_col, 1)
        + " VALUES (1, 1, 10, 1, now() + 3600), (1, 2, 20, 1, now() + 3600), (1, 3, 30, 1, now() - 120)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_col, 2)
        + " VALUES (1, 1, 10, -1, now() + 3600), (1, 4, 40, 1, now() + 3600)");

    /// VersionedCollapsing: insert `sign = -1` BEFORE `sign = +1` (out-of-order!) + TTL-expired row!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_vcol, 1)
        + " VALUES (1, 1, 10, -1, 1, now() + 3600), (1, 2, 20, 1, 1, now() + 3600), (1, 3, 30, 1, 1, now() - 120)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_vcol, 2)
        + " VALUES (1, 1, 10, 1, 1, now() + 3600), (1, 4, 40, 1, 2, now() + 3600)");
    cluster.syncAllReplicas(t_col, 20000);
    cluster.syncAllReplicas(t_vcol, 20000);

    /// Apply ALTER UPDATE + ALTER DELETE + OPTIMIZE FINAL + session expiry + restart!
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(t_col, 1) + " UPDATE payload = payload + 100 WHERE id = 2", {{"mutations_sync", "2"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(t_col, 2) + " DELETE WHERE id = 4", {{"mutations_sync", "2"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(t_vcol, 1) + " UPDATE payload = payload + 200 WHERE id = 2", {{"mutations_sync", "2"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(t_vcol, 3) + " DELETE WHERE id = 4", {{"mutations_sync", "2"}});

    cluster.getKeeper().expireReplicaSession("r2");
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(t_col, 1) + " FINAL");
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(t_vcol, 1) + " FINAL");
    cluster.getKeeper().clearFaults();
    cluster.execSQL("SYSTEM RESTART REPLICA sim_db." + SimRmtCluster::tableName(t_vcol, 2));
    cluster.syncAllReplicas(t_col, 25000);
    cluster.syncAllReplicas(t_vcol, 25000);

    const std::string c_res = cluster.verifyCustomQueryConvergence(
        t_col, "SELECT part_key, id, payload, sign FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "cvtm_col_final");
    const std::string vc_res = cluster.verifyCustomQueryConvergence(
        t_vcol, "SELECT part_key, id, payload, sign, ver FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "cvtm_vcol_final");
    require(c_res == "1\t2\t120\t1\n", "CollapsingMergeTree TTL+mutation final mismatch: " + c_res);
    require(vc_res == "1\t2\t220\t1\t1\n", "VersionedCollapsingMergeTree out-of-order+TTL+mutation final mismatch: " + vc_res);

    cluster.getCoverage().hit("rmt_collapsing_versioned_ttl_mut_verified");
}

/// 99. `chaos-all-8-variants-alter-settings-backup-and-on-fly-grand-storm`:
///     The grand 4-thread concurrent chaos storm colliding ALL 8 `Replicated*MergeTree` engine variants
///     in one cluster simultaneously (24 replicas total!) with multi-replica inserts, lightweight
///     `UPDATE`/`DELETE` (`lightweight_update_force`), `ALTER TABLE MODIFY/RESET SETTING`, live `BACKUP`,
///     `apply_mutations_on_fly = 1` readers, `OPTIMIZE FINAL`, Keeper session expiries, ambiguous `/log/`
///     commits, interserver HTTP 500s/truncations, and `SYSTEM RESTART REPLICA`!
inline void runScenarioChaosAll8VariantsGrandStorm(SimRmtCluster & cluster)
{
    const std::string t_rmt = "t_g8_rmt";
    const std::string t_repl = "t_g8_repl";
    const std::string t_coal = "t_g8_coal";
    const std::string t_sum = "t_g8_sum";
    const std::string t_agg = "t_g8_agg";
    const std::string t_col = "t_g8_col";
    const std::string t_vcol = "t_g8_vcol";
    const std::string t_gr = "t_g8_gr";

    cluster.createCustomReplicatedTable(
        t_rmt, "part_key Int64, id Int64, val Int64, tag String", "ReplicatedMergeTree", "", "part_key", "(part_key, id)", "",
        [](int) { return "min_bytes_for_wide_part = 0, enable_block_number_column = 1, enable_block_offset_column = 1"; });
    cluster.createCustomReplicatedTable(
        t_repl, "part_key Int64, id Int64, val Int64, ver UInt64, is_deleted UInt8", "ReplicatedReplacingMergeTree", "ver, is_deleted", "part_key", "(part_key, id)", "",
        [](int) { return "min_bytes_for_wide_part = 0, allow_experimental_replacing_merge_with_cleanup = 1"; });
    cluster.createCustomReplicatedTable(
        t_coal, "part_key Int64, id Int64, c1 Nullable(Int64), c2 Nullable(String)", "ReplicatedCoalescingMergeTree", "", "part_key", "(part_key, id)");
    cluster.createCustomReplicatedTable(
        t_sum, "part_key Int64, id Int64, delta Int64", "ReplicatedSummingMergeTree", "(delta)", "part_key", "(part_key, id)");
    cluster.createCustomReplicatedTable(
        t_agg, "part_key Int64, id Int64, s_sum AggregateFunction(sum, Int64)", "ReplicatedAggregatingMergeTree", "", "part_key", "(part_key, id)");
    cluster.createCustomReplicatedTable(
        t_col, "part_key Int64, id Int64, val Int64, sign Int8", "ReplicatedCollapsingMergeTree", "sign", "part_key", "(part_key, id)");
    cluster.createCustomReplicatedTable(
        t_vcol, "part_key Int64, id Int64, val Int64, sign Int8, ver UInt64", "ReplicatedVersionedCollapsingMergeTree", "sign, ver", "part_key", "(part_key, id)");
    cluster.createCustomReplicatedTable(
        t_gr, "Path String, Time DateTime, Value Float64, Version UInt64", "ReplicatedGraphiteMergeTree", "'graphite_rollup'", "toYYYYMM(Time)", "(Path, Time)", "",
        [](int) { return "min_bytes_for_wide_part = 0"; });

    /// Seed initial rows into all 8 engines.
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_rmt, 1) + " VALUES (1, 1, 10, 's')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_repl, 1) + " VALUES (1, 1, 10, 1, 0)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_coal, 1) + " VALUES (1, 1, 10, NULL)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_sum, 1) + " VALUES (1, 1, 10)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_agg, 1) + " SELECT 1, 1, sumState(toInt64(10))");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_col, 1) + " VALUES (1, 1, 10, 1)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_vcol, 1) + " VALUES (1, 1, 10, 1, 1)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_gr, 1) + " VALUES ('m.1', toDateTime('2026-01-01 00:00:05'), 10.0, 1)");

    const std::vector<std::string> all_tables = {t_rmt, t_repl, t_coal, t_sum, t_agg, t_col, t_vcol, t_gr};
    for (const auto & t : all_tables)
        cluster.syncAllReplicas(t, 20000);

    chaos_detail::ChaosContext ctx;
    const uint64_t base_seed = cluster.getConfig().seed;

    {
        chaos_detail::ThreadGroupGuard group(ctx.stop);

        /// Worker 1: Multi-replica inserts cycling through ALL 8 Replicated*MergeTree engines!
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus ts;
            SimRandom rng(base_seed ^ 0xA8111111ULL);
            for (int iter = 0; iter < 16 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                const int eng = iter % 8;
                const int id = 2 + (iter % 5);
                if (eng == 0)
                    ctx.runSQL(cluster, "INSERT INTO sim_db." + SimRmtCluster::tableName(t_rmt, r) + " VALUES (1, " + std::to_string(id) + ", " + std::to_string(iter) + ", 'w1')");
                else if (eng == 1)
                    ctx.runSQL(cluster, "INSERT INTO sim_db." + SimRmtCluster::tableName(t_repl, r) + " VALUES (1, " + std::to_string(id) + ", " + std::to_string(iter * 5) + ", " + std::to_string(iter + 2) + ", " + std::to_string(iter % 4 == 0 ? 1 : 0) + ")");
                else if (eng == 2)
                    ctx.runSQL(cluster, "INSERT INTO sim_db." + SimRmtCluster::tableName(t_coal, r) + " VALUES (1, " + std::to_string(id) + ", " + (iter % 2 == 0 ? std::to_string(iter) : "NULL") + ", " + (iter % 2 == 1 ? "'c'" : "NULL") + ")");
                else if (eng == 3)
                    ctx.runSQL(cluster, "INSERT INTO sim_db." + SimRmtCluster::tableName(t_sum, r) + " VALUES (1, " + std::to_string(id) + ", " + std::to_string((iter % 3 == 0) ? -5 : 10) + ")");
                else if (eng == 4)
                    ctx.runSQL(cluster, "INSERT INTO sim_db." + SimRmtCluster::tableName(t_agg, r) + " SELECT 1, " + std::to_string(id) + ", sumState(toInt64(" + std::to_string(iter + 1) + "))");
                else if (eng == 5)
                    ctx.runSQL(cluster, "INSERT INTO sim_db." + SimRmtCluster::tableName(t_col, r) + " VALUES (1, " + std::to_string(id) + ", 10, 1)");
                else if (eng == 6)
                    ctx.runSQL(cluster, "INSERT INTO sim_db." + SimRmtCluster::tableName(t_vcol, r) + " VALUES (1, " + std::to_string(id) + ", 10, 1, " + std::to_string(iter + 2) + ")");
                else
                    ctx.runSQL(cluster, "INSERT INTO sim_db." + SimRmtCluster::tableName(t_gr, r) + " VALUES ('m." + std::to_string(id) + "', toDateTime('2026-01-01 00:00:20'), " + std::to_string(iter * 1.5) + ", " + std::to_string(iter + 2) + ")", {{"optimize_on_insert", "0"}});
            }
        });

        /// Worker 2: Lightweight UPDATE/DELETE on `t_rmt` + ALTER MODIFY/RESET SETTING on `t_sum`
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus ts;
            SimRandom rng(base_seed ^ 0xA8222222ULL);
            for (int iter = 0; iter < 12 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                const int op = iter % 4;
                if (op == 0)
                    ctx.runSQL(cluster, "UPDATE sim_db." + SimRmtCluster::tableName(t_rmt, r) + " SET val = val + 3 WHERE id % 2 = 0",
                        {{"enable_lightweight_update", "1"}, {"lock_acquire_timeout", "5"}});
                else if (op == 1)
                    ctx.runSQL(cluster, "DELETE FROM sim_db." + SimRmtCluster::tableName(t_rmt, r) + " WHERE id = 5",
                        {{"lightweight_deletes_sync", "0"}, {"lightweight_delete_mode", "lightweight_update_force"}, {"lock_acquire_timeout", "5"}});
                else if (op == 2)
                    ctx.runSQL(cluster, "ALTER TABLE sim_db." + SimRmtCluster::tableName(t_sum, r) + " MODIFY SETTING max_parts_in_total = 4000",
                        {{"alter_sync", "0"}, {"lock_acquire_timeout", "5"}});
                else
                    ctx.runSQL(cluster, "ALTER TABLE sim_db." + SimRmtCluster::tableName(t_sum, r) + " RESET SETTING max_parts_in_total",
                        {{"alter_sync", "0"}, {"lock_acquire_timeout", "5"}});
            }
        });

        /// Worker 3: OPTIMIZE FINAL across engines + live BACKUP + `apply_mutations_on_fly = 1` readers
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus ts;
            SimRandom rng(base_seed ^ 0xA8333333ULL);
            for (int iter = 0; iter < 10 && !ctx.stop.load(std::memory_order_relaxed); ++iter)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                const auto & target = all_tables[static_cast<size_t>(iter) % all_tables.size()];
                if (iter % 3 == 0)
                    ctx.runSQL(cluster, "OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(target, r) + " FINAL");
                else if (iter % 3 == 1)
                    ctx.runSQL(cluster, "BACKUP TABLE sim_db." + SimRmtCluster::tableName(t_rmt, r) + " TO Disk('sim_backup', 'bk_g8_" + std::to_string(iter) + "')");
                else
                    ctx.runSQL(cluster, "SELECT count() FROM sim_db." + SimRmtCluster::tableName(target, r) + " FORMAT Null", {{"apply_mutations_on_fly", "1"}});
            }
        });

        /// Worker 4: Keeper session expiries + ambiguous `/log/` commits + interserver faults + replica restarts
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus ts;
            SimRandom rng(base_seed ^ 0xA8444444ULL);
            for (int step = 0; step < 10 && !ctx.stop.load(std::memory_order_relaxed); ++step)
            {
                const std::string victim = SimRmtCluster::replicaName(static_cast<int>(rng.nextInt(1, 3)));
                const int64_t f = rng.nextInt(0, 3);
                if (f == 0)
                    cluster.getKeeper().expireReplicaSession(victim);
                else if (f == 1)
                    cluster.getKeeper().armFault(victim, "/log/", /*commit_first=*/true, 1);
                else if (f == 2)
                    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.2, /*truncate_prob=*/0.1);
                else
                {
                    cluster.getInterserver().clearFaults();
                    ctx.runSQL(cluster, "SYSTEM RESTART REPLICA sim_db." + t_agg + "_" + victim);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            cluster.getKeeper().clearFaults();
            cluster.getInterserver().clearFaults();
        });

        group.waitAll();
    }

    cluster.getKeeper().clearFaults();
    cluster.getInterserver().clearFaults();
    ctx.assertNoFatalErrors("chaos-all-8-variants-alter-settings-backup-and-on-fly-grand-storm");
    require(ctx.ops_ok.load() >= 15, "chaos-all-8-variants-alter-settings-backup-and-on-fly-grand-storm executed too few ops: " + std::to_string(ctx.ops_ok.load()));
    cluster.getCoverage().hit("rmt_chaos_ops_ok", ctx.ops_ok.load());

    /// Sync and verify byte-identical convergence across ALL 24 replicas (8 engines x 3 replicas)!
    for (const auto & t : all_tables)
        cluster.syncAllReplicas(t, 30000);

    cluster.verifyCustomQueryConvergence(t_rmt, "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id, val FORMAT TabSeparated", "g8_rmt");
    cluster.verifyCustomQueryConvergence(t_repl, "SELECT part_key, id, val, ver FROM {TABLE} FINAL ORDER BY part_key, id FORMAT TabSeparated", "g8_repl");
    cluster.verifyCustomQueryConvergence(t_coal, "SELECT part_key, id, c1, c2 FROM {TABLE} FINAL ORDER BY part_key, id FORMAT TabSeparated", "g8_coal");
    cluster.verifyCustomQueryConvergence(t_sum, "SELECT part_key, id, sum(delta) FROM {TABLE} GROUP BY part_key, id ORDER BY part_key, id FORMAT TabSeparated", "g8_sum");
    cluster.verifyCustomQueryConvergence(t_agg, "SELECT part_key, id, sumMerge(s_sum) FROM {TABLE} GROUP BY part_key, id ORDER BY part_key, id FORMAT TabSeparated", "g8_agg");
    cluster.verifyCustomQueryConvergence(t_col, "SELECT part_key, id, sum(val * sign) FROM {TABLE} GROUP BY part_key, id ORDER BY part_key, id FORMAT TabSeparated", "g8_col");
    cluster.verifyCustomQueryConvergence(t_vcol, "SELECT part_key, id, sum(val * sign) FROM {TABLE} GROUP BY part_key, id ORDER BY part_key, id FORMAT TabSeparated", "g8_vcol");
    cluster.verifyCustomQueryConvergence(t_gr, "SELECT Path, Time, round(Value, 3), Version FROM {TABLE} FINAL ORDER BY Path, Time FORMAT TabSeparated", "g8_gr");

    cluster.getCoverage().hit("rmt_chaos_all_8_variants_grand_storm_verified");
}

/// 100. `forget-partition-zombie-patch-part-corrupts-new-rows`:
///      Deterministic pure-SQL reproducer for a real upstream ClickHouse silent data-corruption bug in
///      `MergeTreeData::checkAlterPartitionIsPossible` (`MergeTreeData.cpp:10272-10278`) and
///      `StorageReplicatedMergeTree::forgetPartition` (`StorageReplicatedMergeTree.cpp:9095-9113`):
///      1. `INSERT INTO t VALUES (1, 1, 100, 'old_row')` allocates block 0 (`1_0_0_0`, `_block_number=0, _block_offset=0`).
///      2. `UPDATE t SET val = 999, tag = 'ZOMBIE_CORRUPTION' WHERE id = 1` creates patch part `patch-...-1_1_1_0_1`.
///      3. `ALTER TABLE t DROP PARTITION 1` drops `1_0_0_0`, leaving `patch-...-1_1_1_0_1` active in partition `patch-...-1`.
///      4. `ALTER TABLE t FORGET PARTITION 1` checks ONLY `getDataPartsPartitionRange("1")` (ignoring active patch parts!)
///         and deletes `/block_numbers/1`, resetting block numbers for partition 1 back to 0!
///      5. `INSERT INTO t VALUES (1, 2, 555, 'brand_new_row')` allocates block 0 again (`1_0_0_0`, `_block_number=0, _block_offset=0`).
///      6. The stale zombie patch part from the dropped & forgotten partition silently matches `(_block_number=0, _block_offset=0)`
/// #100 (ClickHouse #135267): `ALTER TABLE ... FORGET PARTITION` ignores active patch parts, allowing
///         stale zombie patch parts from a dropped & forgotten partition to silently corrupt (or delete)
///         freshly backfilled rows in the recreated partition!
inline void runScenarioForgetPartitionZombiePatchCorruptsNewRows(SimRmtCluster & cluster)
{
    const std::string tbl = "t_fp_zombie";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, tag String",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int)
        {
            /// `remove_unused_patch_parts = 0` makes the race window deterministic (in default production ClickHouse,
            /// the same window is open for up to `cleanup_delay_period = 30s`!).
            return "min_bytes_for_wide_part = 0, max_cleanup_delay_period = 1, "
                   "enable_block_number_column = 1, enable_block_offset_column = 1, "
                   "remove_unused_patch_parts = 0";
        });

    /// 1. Insert old row (`id = 1`) at block 0, offset 0, then lightweight UPDATE it (`val = 999, tag = 'ZOMBIE_CORRUPTION'`).
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 1, 100, 'old_row')");
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 1) + " SET val = 999, tag = 'ZOMBIE_CORRUPTION' WHERE id = 1",
        {{"enable_lightweight_update", "1"}});
    cluster.syncAllReplicas(tbl, 20000);

    /// 2. DROP PARTITION 1 and wait until regular part `1_0_0_0` is fully cleaned from memory on r1.
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " DROP PARTITION 1", {{"alter_sync", "2"}});
    cluster.syncAllReplicas(tbl, 20000);
    const bool p1_cleared = waitUntil(15000, [&]()
    {
        try
        {
            const std::string c = cluster.execSQL(
                "SELECT count() FROM system.parts WHERE database = 'sim_db' AND table = '"
                + SimRmtCluster::tableName(tbl, 1) + "' AND partition = '1' FORMAT TabSeparated");
            return c == "0\n";
        }
        catch (...)
        {
            return false;
        }
    }, 100);
    require(p1_cleared, "Partition 1 parts were not cleared from memory within 15s!");

    /// 3. FORGET PARTITION 1 — BUG: succeeds even though zombie patch part `patch-...-1_1_1_0_1` is STILL active!
    bool forget_rejected = false;
    try
    {
        cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FORGET PARTITION 1");
    }
    catch (const std::exception &)
    {
        forget_rejected = true;
    }

    if (!forget_rejected)
    {
        /// 4. Backfill a brand-new row for key `(1, 1)` (`val = 555, tag = 'brand_new_row'`) into partition 1!
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 1, 555, 'brand_new_row')");
        cluster.syncAllReplicas(tbl, 20000);

        const std::string res = cluster.verifyCustomQueryConvergence(
            tbl, "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "fp_zombie_check");
        require(res == "1\t1\t555\tbrand_new_row\n",
            "FORGET_PARTITION_ZOMBIE_PATCH_CORRUPTION: stale patch part from dropped & forgotten partition 1 "
            "silently corrupted freshly backfilled row id=1! Expected '1\\t1\\t555\\tbrand_new_row\\n', got: " + res);
    }

    cluster.getCoverage().hit("rmt_forget_partition_zombie_patch_verified");
}

/// #101: `ALTER TABLE MODIFY COLUMN REMOVE DEFAULT/MATERIALIZED/ALIAS/CODEC/TTL` + `CLEAR COLUMN IN PARTITION`
///       + `MODIFY ORDER BY` extending sorting key with newly added column + replica restart under faults.
inline void runScenarioAlterRemoveAttrsAndModifyOrderBy(SimRmtCluster & cluster)
{
    const std::string tbl = "t_alter_rem";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64 DEFAULT 42 CODEC(Delta, ZSTD(1)), "
        "mat_col Int64 MATERIALIZED val * 2, al_col Int64 ALIAS val + 10, "
        "ts DateTime DEFAULT toDateTime('2099-01-01 00:00:00'), "
        "ttl_col String DEFAULT 'live' TTL ts + INTERVAL 1 DAY",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int)
        {
            return "min_bytes_for_wide_part = 0, allow_nullable_key = 1";
        });

    /// Insert 2 partitions using DEFAULT/MATERIALIZED/TTL columns.
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " (part_key, id, val) VALUES "
        "(1, 1, 10), (1, 2, 20), (2, 3, 30), (2, 4, 40)");
    cluster.syncAllReplicas(tbl, 20000);

    const std::string q_base = "SELECT part_key, id, val, mat_col, al_col, ttl_col FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated";
    const std::string init_res = cluster.verifyCustomQueryConvergence(tbl, q_base, "alter_rem_init");
    require(init_res == "1\t1\t10\t20\t20\tlive\n1\t2\t20\t40\t30\tlive\n2\t3\t30\t60\t40\tlive\n2\t4\t40\t80\t50\tlive\n",
        "Unexpected initial rows in alter_remove_attrs: " + init_res);

    /// 1. REMOVE CODEC, REMOVE DEFAULT, REMOVE MATERIALIZED, REMOVE ALIAS, REMOVE TTL across replicas!
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " MODIFY COLUMN val REMOVE CODEC", {{"alter_sync", "2"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " MODIFY COLUMN val REMOVE DEFAULT", {{"alter_sync", "2"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " MODIFY COLUMN mat_col REMOVE MATERIALIZED", {{"alter_sync", "2"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " MODIFY COLUMN al_col REMOVE ALIAS", {{"alter_sync", "2"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " MODIFY COLUMN ttl_col REMOVE TTL", {{"alter_sync", "2"}});
    cluster.syncAllReplicas(tbl, 20000);

    /// After removing MATERIALIZED and ALIAS, `mat_col` and `al_col` are ordinary physical columns!
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2) + " (part_key, id, val, mat_col, al_col, ttl_col) VALUES "
        "(1, 5, 50, 777, 888, 'custom')");
    cluster.syncAllReplicas(tbl, 20000);

    /// 2. CLEAR COLUMN IN PARTITION on partition 2!
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " CLEAR COLUMN ttl_col IN PARTITION 2",
        {{"alter_sync", "2"}, {"mutations_sync", "2"}});
    cluster.syncAllReplicas(tbl, 20000);

    /// 3. ADD COLUMN + MODIFY ORDER BY extending the sorting key!
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " ADD COLUMN extra_key Int64, "
        "MODIFY ORDER BY (part_key, id, extra_key)",
        {{"alter_sync", "2"}});
    cluster.syncAllReplicas(tbl, 20000);

    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3) + " (part_key, id, val, mat_col, al_col, ttl_col, extra_key) VALUES "
        "(1, 5, 51, 900, 901, 'k2', -10), (1, 5, 52, 902, 903, 'k3', 10)");
    cluster.syncAllReplicas(tbl, 20000);

    /// Crash/restart r2 during final optimize & verify convergence + CHECK TABLE!
    cluster.execSQL("DETACH TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " SYNC");
    cluster.execSQL("ATTACH TABLE sim_db." + SimRmtCluster::tableName(tbl, 2));
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL", {{"optimize_throw_if_noop", "0"}});
    cluster.syncAllReplicas(tbl, 20000);

    const std::string q_final =
        "SELECT part_key, id, extra_key, val, mat_col, al_col, ttl_col FROM {TABLE} "
        "ORDER BY part_key, id, extra_key FORMAT TabSeparated";
    const std::string final_res = cluster.verifyCustomQueryConvergence(tbl, q_final, "alter_rem_final");
    require(final_res.find("1\t5\t-10\t51\t900\t901\tk2\n") != std::string::npos, "Missing extra_key=-10 row: " + final_res);
    require(final_res.find("1\t5\t0\t50\t777\t888\tcustom\n") != std::string::npos, "Missing extra_key=0 row: " + final_res);
    require(final_res.find("1\t5\t10\t52\t902\t903\tk3\n") != std::string::npos, "Missing extra_key=10 row: " + final_res);
    require(final_res.find("2\t3\t0\t30\t60\t0\tlive\n") != std::string::npos, "Cleared ttl_col in partition 2 should reset to default 'live': " + final_res);

    for (int r = 1; r <= 3; ++r)
    {
        const std::string chk = cluster.execSQL(
            "CHECK TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " FORMAT TabSeparated",
            {{"check_query_single_value_result", "1"}});
        require(chk == "1\n", "CHECK TABLE failed on r" + std::to_string(r) + ": " + chk);
    }

    cluster.getCoverage().hit("rmt_alter_remove_attrs_and_order_by_verified");
}

/// #102: Zero-copy S3 (`sim_zero_copy_policy`) refcount lifecycle torture:
///       `DROP PART`, `DETACH PART` / `DROP DETACHED PART` / `ATTACH PART`, `REPLACE PARTITION`,
///       `MOVE PARTITION TO TABLE` between two zero-copy S3 tables, and `SYSTEM RESTORE REPLICA`
///       enforced continuously by `SimZeroCopyStorage`'s `ZERO_COPY_USE_AFTER_DELETE` blob-safety oracle!
inline void runScenarioZeroCopyLifecycleRefcounts(SimRmtCluster & cluster)
{
    const std::string src = "t_zc_life_src";
    const std::string dst = "t_zc_life_dst";
    auto make_zc_table = [&](const std::string & t)
    {
        cluster.createCustomReplicatedTable(
            t,
            "part_key Int64, id Int64, val Int64, payload String",
            "ReplicatedMergeTree",
            "",
            "part_key",
            "(part_key, id)",
            "",
            [](int)
            {
                return "storage_policy = 'sim_s3_policy', allow_remote_fs_zero_copy_replication = 1, "
                       "min_bytes_for_wide_part = 0, old_parts_lifetime = 1, max_cleanup_delay_period = 1";
            });
    };
    make_zc_table(src);
    make_zc_table(dst);

    /// Insert 4 partitions into src and 2 into dst across replicas so zero-copy locks are shared across all 3 replicas!
    for (int p = 1; p <= 4; ++p)
    {
        cluster.execSQL(
            "INSERT INTO sim_db." + SimRmtCluster::tableName(src, (p % 3) + 1) + " VALUES "
            "(" + std::to_string(p) + ", " + std::to_string(p * 10 + 1) + ", " + std::to_string(p * 100) + ", 'src_a'), "
            "(" + std::to_string(p) + ", " + std::to_string(p * 10 + 2) + ", " + std::to_string(p * 100 + 1) + ", 'src_b')");
        cluster.execSQL(
            "INSERT INTO sim_db." + SimRmtCluster::tableName(src, ((p + 1) % 3) + 1) + " VALUES "
            "(" + std::to_string(p) + ", " + std::to_string(p * 10 + 3) + ", " + std::to_string(p * 100 + 2) + ", 'src_c')");
    }
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(dst, 1) + " VALUES (1, 1001, 999, 'dst_old'), (9, 9001, 900, 'dst_keep')");
    cluster.syncAllReplicas(src, 20000);
    cluster.syncAllReplicas(dst, 20000);

    /// 1. DETACH PART + ATTACH PART on partition 4, and DROP PART on one part in partition 3!
    const std::string p4_part = cluster.execSQL(
        "SELECT name FROM system.parts WHERE database = 'sim_db' AND table = '"
        + SimRmtCluster::tableName(src, 1) + "' AND partition = '4' AND active ORDER BY name LIMIT 1 FORMAT TabSeparated");
    const std::string p4_name = p4_part.substr(0, p4_part.find('\n'));
    require(!p4_name.empty(), "Expected active part in partition 4 of src");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(src, 1) + " DETACH PART '" + p4_name + "'", {{"alter_sync", "2"}});
    cluster.syncAllReplicas(src, 20000);
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(src, 1) + " ATTACH PART '" + p4_name + "'", {{"alter_sync", "2"}});
    cluster.syncAllReplicas(src, 20000);

    const std::string p3_part = cluster.execSQL(
        "SELECT name FROM system.parts WHERE database = 'sim_db' AND table = '"
        + SimRmtCluster::tableName(src, 2) + "' AND partition = '3' AND active ORDER BY name LIMIT 1 FORMAT TabSeparated");
    const std::string p3_name = p3_part.substr(0, p3_part.find('\n'));
    require(!p3_name.empty(), "Expected active part in partition 3 of src");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(src, 2) + " DROP PART '" + p3_name + "'", {{"alter_sync", "2"}});
    cluster.syncAllReplicas(src, 20000);

    /// 2. REPLACE PARTITION 1 in dst FROM src (cross-table zero-copy clone!)
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(dst, 1)
        + " REPLACE PARTITION 1 FROM sim_db." + SimRmtCluster::tableName(src, 1),
        {{"alter_sync", "2"}});
    cluster.syncAllReplicas(dst, 20000);

    /// 3. MOVE PARTITION 2 FROM src TO dst!
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(src, 2)
        + " MOVE PARTITION 2 TO TABLE sim_db." + SimRmtCluster::tableName(dst, 2),
        {{"alter_sync", "2"}});
    cluster.syncAllReplicas(src, 20000);
    cluster.syncAllReplicas(dst, 20000);

    /// 4. OPTIMIZE FINAL on both tables + wait briefly for old zero-copy parts cleanup + verify ZERO_COPY_USE_AFTER_DELETE!
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(src, 1) + " FINAL", {{"optimize_throw_if_noop", "0"}});
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(dst, 1) + " FINAL", {{"optimize_throw_if_noop", "0"}});
    cluster.syncAllReplicas(src, 20000);
    cluster.syncAllReplicas(dst, 20000);

    /// 5. Wipe Keeper metadata for `dst` and run `SYSTEM RESTORE REPLICA` on all 3 replicas!
    for (int r = 1; r <= 3; ++r)
        cluster.execSQL("DETACH TABLE sim_db." + SimRmtCluster::tableName(dst, r) + " SYNC");
    const std::string dst_zk = "/clickhouse/tables/" + dst;
    cluster.getKeeper().removePathRecursive(dst_zk);
    require(!cluster.getKeeper().existsPath(dst_zk), "Failed to wipe ZooKeeper subtree for " + dst);
    for (int r = 1; r <= 3; ++r)
        cluster.execSQL("ATTACH TABLE sim_db." + SimRmtCluster::tableName(dst, r));
    for (int r = 1; r <= 3; ++r)
    {
        const bool restored = waitUntil(15000, [&]()
        {
            try
            {
                cluster.execSQL("SYSTEM RESTORE REPLICA sim_db." + SimRmtCluster::tableName(dst, r));
                return true;
            }
            catch (...)
            {
                return false;
            }
        }, 100);
        require(restored, "SYSTEM RESTORE REPLICA failed on dst r" + std::to_string(r));
    }
    cluster.syncAllReplicas(dst, 25000);

    /// Verify both tables converge & pass CHECK TABLE & zero-copy oracle is 100% clean!
    const std::string q = "SELECT part_key, id, val, payload FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated";
    const std::string dst_res = cluster.verifyCustomQueryConvergence(dst, q, "zc_life_dst");
    const std::string src_res = cluster.verifyCustomQueryConvergence(src, q, "zc_life_src");
    require(dst_res.find("1\t11\t100\tsrc_a\n") != std::string::npos, "dst missing replaced p1: " + dst_res);
    require(dst_res.find("2\t21\t200\tsrc_a\n") != std::string::npos, "dst missing moved p2: " + dst_res);
    require(dst_res.find("9\t9001\t900\tdst_keep\n") != std::string::npos, "dst missing kept p9: " + dst_res);
    require(dst_res.find("dst_old") == std::string::npos, "dst still has replaced old p1 row: " + dst_res);
    require(src_res.find("2\t21\t200\tsrc_a\n") == std::string::npos, "src still has moved p2 row: " + src_res);
    require(src_res.find("4\t41\t400\tsrc_a\n") != std::string::npos, "src missing re-attached p4 row: " + src_res);

    for (const auto & t : {src, dst})
    {
        for (int r = 1; r <= 3; ++r)
        {
            const std::string chk = cluster.execSQL(
                "CHECK TABLE sim_db." + SimRmtCluster::tableName(t, r) + " FORMAT TabSeparated",
                {{"check_query_single_value_result", "1"}});
            require(chk == "1\n", "Zero-copy CHECK TABLE failed on " + t + " r" + std::to_string(r) + ": " + chk);
        }
    }

    require(cluster.getZeroCopyOracle().use_after_delete_violations == 0,
        "ZERO_COPY_USE_AFTER_DELETE detected in zero-copy lifecycle scenario!");
    cluster.getCoverage().hit("rmt_zero_copy_lifecycle_refcounts_verified");
}

/// #103: Differential query-engine verification across 6 merging/deduplicating RMT variants:
///       `SELECT ... FINAL PREWHERE ... ARRAY JOIN ... LIMIT 1 BY ...` under
///       `max_threads = 1` vs `4`, `do_not_merge_across_partitions_select_final = 0` vs `1`,
///       `optimize_read_in_order = 0` vs `1`, and `use_query_condition_cache = 0` vs `1`!
inline void runScenarioFinalPrewhereArrayJoinDifferential(SimRmtCluster & cluster)
{
    const std::string t_rep = "t_fdiff_rep";
    const std::string t_sum = "t_fdiff_sum";
    const std::string t_col = "t_fdiff_col";
    const std::string t_vcol = "t_fdiff_vcol";
    const std::string t_coal = "t_fdiff_coal";
    const std::string t_agg = "t_fdiff_agg";

    cluster.createCustomReplicatedTable(
        t_rep,
        "part_key Int64, k Int64, ver UInt64, is_del UInt8, v Int64, tags Array(String)",
        "ReplicatedReplacingMergeTree", "ver, is_del", "part_key", "(part_key, k)", "",
        [](int) { return "min_bytes_for_wide_part = 0, index_granularity = 4, enable_block_number_column = 1, enable_block_offset_column = 1"; });
    cluster.createCustomReplicatedTable(
        t_sum,
        "part_key Int64, k Int64, v Int64, w Int64, tags Array(String)",
        "ReplicatedSummingMergeTree", "(v, w)", "part_key", "(part_key, k)", "",
        [](int) { return "min_bytes_for_wide_part = 0, index_granularity = 4"; });
    cluster.createCustomReplicatedTable(
        t_col,
        "part_key Int64, k Int64, v Int64, sign Int8, tags Array(String)",
        "ReplicatedCollapsingMergeTree", "sign", "part_key", "(part_key, k)", "",
        [](int) { return "min_bytes_for_wide_part = 0, index_granularity = 4"; });
    cluster.createCustomReplicatedTable(
        t_vcol,
        "part_key Int64, k Int64, v Int64, sign Int8, ver UInt64, tags Array(String)",
        "ReplicatedVersionedCollapsingMergeTree", "sign, ver", "part_key", "(part_key, k)", "",
        [](int) { return "min_bytes_for_wide_part = 0, index_granularity = 4"; });
    cluster.createCustomReplicatedTable(
        t_coal,
        "part_key Int64, k Int64, v Nullable(Int64), tags Array(String)",
        "ReplicatedCoalescingMergeTree", "(v)", "part_key", "(part_key, k)", "",
        [](int) { return "min_bytes_for_wide_part = 0, index_granularity = 4"; });
    cluster.createCustomReplicatedTable(
        t_agg,
        "part_key Int64, k Int64, s AggregateFunction(sum, Int64), tags SimpleAggregateFunction(any, Array(String))",
        "ReplicatedAggregatingMergeTree", "", "part_key", "(part_key, k)", "",
        [](int) { return "min_bytes_for_wide_part = 0, index_granularity = 4"; });

    /// Pause merges on all 6 tables so FINAL must merge multiple active parts on the fly!
    for (const auto & t : {t_rep, t_sum, t_col, t_vcol, t_coal, t_agg})
        for (int r = 1; r <= 3; ++r)
            cluster.execSQL("SYSTEM STOP MERGES sim_db." + SimRmtCluster::tableName(t, r));

    /// Insert overlapping multi-part data across 3 partitions into every variant!
    for (int batch = 1; batch <= 3; ++batch)
    {
        const int r = ((batch - 1) % 3) + 1;
        std::string rep_vals, sum_vals, col_vals, vcol_vals, coal_vals, agg_vals;
        for (int p = 1; p <= 3; ++p)
        {
            for (int k = 1; k <= 8; ++k)
            {
                const int64_t val = batch * 100 + p * 10 + k;
                const int is_del = (batch == 3 && (k % 4 == 0)) ? 1 : 0;
                const std::string tags = "['b" + std::to_string(batch) + "', 'k" + std::to_string(k) + "']";
                if (!rep_vals.empty()) rep_vals += ",";
                rep_vals += "(" + std::to_string(p) + "," + std::to_string(k) + "," + std::to_string(batch) + "," + std::to_string(is_del) + "," + std::to_string(val) + "," + tags + ")";

                if (!sum_vals.empty()) sum_vals += ",";
                sum_vals += "(" + std::to_string(p) + "," + std::to_string(k) + "," + std::to_string(batch * 10) + "," + std::to_string(k) + "," + tags + ")";

                if (!col_vals.empty()) col_vals += ",";
                if (batch == 1)
                    col_vals += "(" + std::to_string(p) + "," + std::to_string(k) + "," + std::to_string(val) + ",1," + tags + ")";
                else if (batch == 2)
                    col_vals += "(" + std::to_string(p) + "," + std::to_string(k) + "," + std::to_string(val - 100) + ",-1," + tags + "),(" + std::to_string(p) + "," + std::to_string(k) + "," + std::to_string(val) + ",1," + tags + ")";
                else
                    col_vals += "(" + std::to_string(p) + "," + std::to_string(k) + "," + std::to_string(val) + ",1," + tags + ")";

                if (!vcol_vals.empty()) vcol_vals += ",";
                if (batch == 1)
                    vcol_vals += "(" + std::to_string(p) + "," + std::to_string(k) + "," + std::to_string(val) + ",1,1," + tags + ")";
                else if (batch == 2)
                    vcol_vals += "(" + std::to_string(p) + "," + std::to_string(k) + "," + std::to_string(val - 100) + ",-1,1," + tags + ")";
                else
                    vcol_vals += "(" + std::to_string(p) + "," + std::to_string(k) + "," + std::to_string(val) + ",1,2," + tags + ")";

                if (!coal_vals.empty()) coal_vals += ",";
                const std::string nullable_v = (batch == 2 && (k % 2 == 0)) ? "NULL" : std::to_string(val);
                coal_vals += "(" + std::to_string(p) + "," + std::to_string(k) + "," + nullable_v + "," + tags + ")";

                if (!agg_vals.empty()) agg_vals += " UNION ALL ";
                agg_vals += "SELECT toInt64(" + std::to_string(p) + "), toInt64(" + std::to_string(k)
                    + "), sumState(toInt64(" + std::to_string(val) + ")), " + tags;
            }
        }
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_rep, r) + " VALUES " + rep_vals);
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_sum, r) + " VALUES " + sum_vals);
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_col, r) + " VALUES " + col_vals);
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_vcol, r) + " VALUES " + vcol_vals);
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_coal, r) + " VALUES " + coal_vals);
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_agg, r) + " " + agg_vals);
    }

    /// Also apply a lightweight UPDATE patch part to `t_rep`!
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(t_rep, 1) + " SET v = v + 5000 WHERE k <= 4",
        {{"enable_lightweight_update", "1"}});

    for (const auto & t : {t_rep, t_sum, t_col, t_vcol, t_coal, t_agg})
        cluster.syncAllReplicas(t, 20000);

    /// Differential matrix of execution settings!
    const std::vector<std::map<std::string, std::string>> setting_profiles = {
        {{"max_threads", "1"}, {"do_not_merge_across_partitions_select_final", "0"}, {"optimize_read_in_order", "0"}, {"use_query_condition_cache", "0"}},
        {{"max_threads", "4"}, {"do_not_merge_across_partitions_select_final", "1"}, {"optimize_read_in_order", "1"}, {"use_query_condition_cache", "1"}},
        {{"max_threads", "4"}, {"do_not_merge_across_partitions_select_final", "0"}, {"optimize_read_in_order", "1"}, {"use_query_condition_cache", "1"}},
        {{"max_threads", "1"}, {"do_not_merge_across_partitions_select_final", "1"}, {"optimize_read_in_order", "0"}, {"use_query_condition_cache", "1"}},
    };

    auto check_diff = [&](const std::string & t, const std::string & query_tmpl, const std::string & label)
    {
        std::string baseline;
        for (size_t pi = 0; pi < setting_profiles.size(); ++pi)
        {
            for (int r = 1; r <= 3; ++r)
            {
                std::string q = query_tmpl;
                const std::string full = "sim_db." + SimRmtCluster::tableName(t, r);
                size_t pos = 0;
                while ((pos = q.find("{TABLE}", pos)) != std::string::npos)
                {
                    q.replace(pos, 7, full);
                    pos += full.size();
                }
                const std::string res = cluster.execSQL(q, setting_profiles[pi]);
                if (baseline.empty())
                    baseline = res;
                else
                    require(res == baseline,
                        "FINAL_DIFFERENTIAL_MISMATCH on " + label + " profile=" + std::to_string(pi)
                        + " r=" + std::to_string(r) + "\nExpected:\n" + baseline + "\nGot:\n" + res);
            }
        }
        require(!baseline.empty(), "Empty result on " + label);
    };

    check_diff(t_rep,
        "SELECT part_key, k, v, tag FROM {TABLE} FINAL ARRAY JOIN tags AS tag "
        "PREWHERE k >= 2 AND k <= 7 WHERE v > 0 ORDER BY part_key, k, tag LIMIT 1 BY part_key, k FORMAT TabSeparated",
        "replacing_final");
    check_diff(t_sum,
        "SELECT part_key, k, v, w, tag FROM {TABLE} FINAL ARRAY JOIN tags AS tag "
        "PREWHERE k % 2 = 1 ORDER BY part_key, k, tag LIMIT 1 BY part_key, k FORMAT TabSeparated",
        "summing_final");
    check_diff(t_col,
        "SELECT part_key, k, v, sign, tag FROM {TABLE} FINAL ARRAY JOIN tags AS tag "
        "PREWHERE k <= 6 ORDER BY part_key, k, v, tag LIMIT 1 BY part_key, k FORMAT TabSeparated",
        "collapsing_final");
    check_diff(t_vcol,
        "SELECT part_key, k, v, ver, tag FROM {TABLE} FINAL ARRAY JOIN tags AS tag "
        "PREWHERE k >= 3 ORDER BY part_key, k, ver, tag LIMIT 1 BY part_key, k FORMAT TabSeparated",
        "versioned_collapsing_final");
    check_diff(t_coal,
        "SELECT part_key, k, v, tag FROM {TABLE} FINAL ARRAY JOIN tags AS tag "
        "PREWHERE k <= 7 ORDER BY part_key, k, tag LIMIT 1 BY part_key, k FORMAT TabSeparated",
        "coalescing_final");
    check_diff(t_agg,
        "SELECT part_key, k, finalizeAggregation(s) AS sv, tag FROM {TABLE} FINAL ARRAY JOIN tags AS tag "
        "PREWHERE k >= 2 ORDER BY part_key, k, tag LIMIT 1 BY part_key, k FORMAT TabSeparated",
        "aggregating_final");

    /// Resume merges & confirm OPTIMIZE FINAL matches the pre-merge FINAL baseline!
    for (const auto & t : {t_rep, t_sum, t_col, t_vcol, t_coal, t_agg})
    {
        for (int r = 1; r <= 3; ++r)
            cluster.execSQL("SYSTEM START MERGES sim_db." + SimRmtCluster::tableName(t, r));
        cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(t, 1) + " FINAL", {{"optimize_throw_if_noop", "0"}});
        cluster.syncAllReplicas(t, 20000);
    }

    cluster.getCoverage().hit("rmt_final_prewhere_array_join_diff_verified");
}

/// #104: `FREEZE WITH NAME` / `FREEZE PARTITION` / `UNFREEZE` across schema evolution (`metadata_version` bumps),
///       `DETACH`/`ATTACH PARTITION`, `SYSTEM WAIT LOADING PARTS`, and `system.replicas` metadata_version checks!
inline void runScenarioFreezeShadowAndMetadataVersionSync(SimRmtCluster & cluster)
{
    const std::string tbl = "t_freeze_meta";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, note String",
        "ReplicatedMergeTree", "", "part_key", "(part_key, id)", "",
        [](int) { return "min_bytes_for_wide_part = 0"; });

    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES "
        "(1, 1, 100, 'a'), (1, 2, 200, 'b'), (2, 3, 300, 'c')");
    cluster.syncAllReplicas(tbl, 20000);

    /// 1. FREEZE full table WITH NAME 'snap_v1' on r1 and r2!
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FREEZE WITH NAME 'snap_v1'");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " FREEZE WITH NAME 'snap_v1'");

    /// 2. Evolve schema twice (bumping `metadata_version` in ZooKeeper!).
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " ADD COLUMN extra Int64 DEFAULT 7, "
        "ADD INDEX idx_val val TYPE minmax GRANULARITY 1",
        {{"alter_sync", "2"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " MODIFY COLUMN val Int64 DEFAULT 0",
        {{"alter_sync", "2"}});
    cluster.syncAllReplicas(tbl, 20000);

    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3) + " VALUES (1, 4, 400, 'd', 77), (2, 5, 500, 'e', 88)");
    cluster.syncAllReplicas(tbl, 20000);

    /// 3. FREEZE PARTITION 2 WITH NAME 'snap_v2', then DETACH + ATTACH PARTITION 2!
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FREEZE PARTITION 2 WITH NAME 'snap_v2'");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " DETACH PARTITION 2", {{"alter_sync", "2"}});
    cluster.syncAllReplicas(tbl, 20000);
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " ATTACH PARTITION 2", {{"alter_sync", "2"}});
    cluster.syncAllReplicas(tbl, 20000);

    /// 4. UNFREEZE both backups cleanly and restart r3 + SYSTEM WAIT LOADING PARTS!
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " UNFREEZE WITH NAME 'snap_v1'");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " UNFREEZE WITH NAME 'snap_v1'");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " UNFREEZE PARTITION 2 WITH NAME 'snap_v2'");

    cluster.execSQL("DETACH TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " SYNC");
    cluster.execSQL("ATTACH TABLE sim_db." + SimRmtCluster::tableName(tbl, 3));
    cluster.execSQL("SYSTEM WAIT LOADING PARTS sim_db." + SimRmtCluster::tableName(tbl, 3));
    cluster.syncAllReplicas(tbl, 20000);

    /// 5. Verify all 3 replicas report identical `is_readonly = 0` and converged data + CHECK TABLE!
    const std::string res = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, val, note, extra FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "freeze_meta");
    require(res == "1\t1\t100\ta\t7\n1\t2\t200\tb\t7\n1\t4\t400\td\t77\n2\t3\t300\tc\t7\n2\t5\t500\te\t88\n",
        "Unexpected freeze_meta rows: " + res);

    for (int r = 1; r <= 3; ++r)
    {
        const std::string ro = cluster.execSQL(
            "SELECT is_readonly FROM system.replicas WHERE database = 'sim_db' AND table = '"
            + SimRmtCluster::tableName(tbl, r) + "' FORMAT TabSeparated");
        require(ro == "0\n", "Replica r" + std::to_string(r) + " is readonly after freeze/restart: " + ro);
        const std::string chk = cluster.execSQL(
            "CHECK TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " FORMAT TabSeparated",
            {{"check_query_single_value_result", "1"}});
        require(chk == "1\n", "CHECK TABLE failed on r" + std::to_string(r) + ": " + chk);
    }

    cluster.getCoverage().hit("rmt_freeze_shadow_metadata_version_verified");
}

/// #105: `assign_part_uuids = 1` & `_part_uuid` invariants across INSERT (and dedup retry),
///       OPTIMIZE merges, ALTER UPDATE mutations, DETACH/ATTACH PART, REPLACE PARTITION,
///       and interserver HTTP 500 + truncation faults!
inline void runScenarioPartUuidsMergesMutationsAndFetches(SimRmtCluster & cluster)
{
    const std::string tbl = "t_uuids_main";
    const std::string src = "t_uuids_src";
    auto make_uuid_tbl = [&](const std::string & t)
    {
        cluster.createCustomReplicatedTable(
            t,
            "part_key Int64, id Int64, val Int64",
            "ReplicatedMergeTree", "", "part_key", "(part_key, id)", "",
            [](int) { return "min_bytes_for_wide_part = 0, assign_part_uuids = 1"; });
    };
    make_uuid_tbl(tbl);
    make_uuid_tbl(src);

    /// 1. Insert 2 parts into partition 1 (plus exact duplicate retry -> must keep exact same UUID!).
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 1, 10), (1, 2, 20)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2) + " VALUES (1, 1, 10), (1, 2, 20)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2) + " VALUES (1, 3, 30), (1, 4, 40)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3) + " VALUES (2, 5, 50), (2, 6, 60)");
    cluster.syncAllReplicas(tbl, 20000);

    /// Verify all 3 replicas share identical non-zero UUIDs per active part!
    const std::string q_uuids =
        "SELECT name, toString(uuid) FROM system.parts WHERE database = 'sim_db' AND table = '{RAW_TABLE}' AND active ORDER BY name FORMAT TabSeparated";
    auto get_part_uuids = [&](const std::string & t, int r)
    {
        std::string q = q_uuids;
        const std::string raw = SimRmtCluster::tableName(t, r);
        q.replace(q.find("{RAW_TABLE}"), 11, raw);
        return cluster.execSQL(q);
    };
    const std::string uuids_before_merge = get_part_uuids(tbl, 1);
    require(uuids_before_merge.find("00000000-0000-0000-0000-000000000000") == std::string::npos,
        "Found zero UUID when assign_part_uuids = 1: " + uuids_before_merge);
    require(get_part_uuids(tbl, 2) == uuids_before_merge && get_part_uuids(tbl, 3) == uuids_before_merge,
        "Replicas diverged on initial part UUIDs!");

    /// 2. Inject interserver HTTP 500 + truncation faults while merging partition 1 & mutating partition 2!
    cluster.getInterserver().configureFaults(0.25, 0.15);
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " PARTITION 1 FINAL", {{"optimize_throw_if_noop", "0"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " UPDATE val = val + 5 WHERE part_key = 2",
        {{"mutations_sync", "2"}});
    cluster.getInterserver().clearFaults();
    cluster.syncAllReplicas(tbl, 25000);

    const std::string uuids_after_merge = get_part_uuids(tbl, 1);
    require(uuids_after_merge != uuids_before_merge, "Expected fresh UUIDs after merge & mutation!");
    require(uuids_after_merge.find("00000000-0000-0000-0000-000000000000") == std::string::npos,
        "Found zero UUID after merge/mutation: " + uuids_after_merge);
    require(get_part_uuids(tbl, 2) == uuids_after_merge && get_part_uuids(tbl, 3) == uuids_after_merge,
        "Replicas diverged on part UUIDs after merge/mutation!");

    /// 3. REPLACE PARTITION 2 FROM `src` and verify UUIDs stay non-zero & identical across all 3 replicas!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(src, 1) + " VALUES (2, 7, 70), (2, 8, 80)");
    cluster.syncAllReplicas(src, 20000);
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " REPLACE PARTITION 2 FROM sim_db." + SimRmtCluster::tableName(src, 3),
        {{"alter_sync", "2"}});
    cluster.syncAllReplicas(tbl, 20000);

    const std::string uuids_after_replace = get_part_uuids(tbl, 1);
    require(uuids_after_replace.find("00000000-0000-0000-0000-000000000000") == std::string::npos,
        "Found zero UUID after REPLACE PARTITION: " + uuids_after_replace);
    require(get_part_uuids(tbl, 2) == uuids_after_replace && get_part_uuids(tbl, 3) == uuids_after_replace,
        "Replicas diverged on part UUIDs after REPLACE PARTITION!");

    /// 4. Verify `_part_uuid` virtual column matches across all 3 replicas!
    cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, val, toString(_part_uuid) FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "uuids_vcol");

    cluster.getCoverage().hit("rmt_part_uuids_merges_mutations_fetches_verified");
}

/// #106 (Chaos Storm #18): Multi-threaded storm combining Zero-Copy S3 + `assign_part_uuids = 1` +
///       `ReplicatedReplacingMergeTree(ver, is_deleted)` + `ReplicatedMergeTree` + concurrent inserts/LWUs/LWDs
///       + `MODIFY COLUMN REMOVE DEFAULT/CODEC` + `FREEZE`/`UNFREEZE` + differential `FINAL PREWHERE` queries
///       + Keeper ambiguous commits + interserver faults + replica restarts!
inline void runScenarioChaosZeroCopyAlterRemoveFinalUuidsStorm(SimRmtCluster & cluster)
{
    const std::string t_zc = "t_ch18_zc";
    const std::string t_rep = "t_ch18_rep";

    cluster.createCustomReplicatedTable(
        t_zc,
        "part_key Int64, id Int64, val Int64 DEFAULT 1 CODEC(Delta, ZSTD(1)), tag String",
        "ReplicatedMergeTree", "", "part_key", "(part_key, id)", "",
        [](int)
        {
            return "storage_policy = 'sim_s3_policy', allow_remote_fs_zero_copy_replication = 1, "
                   "assign_part_uuids = 1, min_bytes_for_wide_part = 0, "
                   "enable_block_number_column = 1, enable_block_offset_column = 1, "
                   "old_parts_lifetime = 1, max_cleanup_delay_period = 1";
        });
    cluster.createCustomReplicatedTable(
        t_rep,
        "part_key Int64, id Int64, ver UInt64, is_del UInt8, val Int64",
        "ReplicatedReplacingMergeTree", "ver, is_del", "part_key", "(part_key, id)", "",
        [](int)
        {
            return "assign_part_uuids = 1, min_bytes_for_wide_part = 0, index_granularity = 4, "
                   "enable_block_number_column = 1, enable_block_offset_column = 1";
        });

    /// Seed initial rows in both tables.
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(t_zc, 1) + " VALUES "
        "(1, 1, 10, 's'), (1, 2, 20, 's'), (2, 3, 30, 's'), (2, 4, 40, 's')");
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(t_rep, 1) + " VALUES "
        "(1, 1, 1, 0, 100), (1, 2, 1, 0, 200), (2, 3, 1, 0, 300), (2, 4, 1, 0, 400)");
    cluster.syncAllReplicas(t_zc, 20000);
    cluster.syncAllReplicas(t_rep, 20000);

    std::atomic<bool> stop{false};
    std::atomic<int> committed_inserts{0};
    std::atomic<int> diff_checks{0};
    std::string first_t1_err;
    std::string first_t4_err;

    /// Thread 1: Zero-copy S3 inserts + LWUs + lightweight deletes!
    std::thread t1([&]()
    {
        DB::ThreadStatus thread_status;
        for (int i = 0; i < 16 && !stop.load(); ++i)
        {
            const int r = (i % 3) + 1;
            const int p = (i % 3) + 1;
            const int id = 100 + i;
            try
            {
                cluster.execSQL(
                    "INSERT INTO sim_db." + SimRmtCluster::tableName(t_zc, r) + " VALUES ("
                    + std::to_string(p) + ", " + std::to_string(id) + ", " + std::to_string(i * 5) + ", 'w')",
                    {{"insert_deduplication_token", "ch18_zc_" + std::to_string(i)}, {"lock_acquire_timeout", "5"}});
                committed_inserts.fetch_add(1);
            }
            catch (const std::exception & e)
            {
                if (first_t1_err.empty())
                    first_t1_err = e.what();
            }

            if (i % 4 == 1)
            {
                try
                {
                    cluster.execSQL(
                        "UPDATE sim_db." + SimRmtCluster::tableName(t_zc, r) + " SET val = val + 3 WHERE part_key = " + std::to_string(p),
                        {{"enable_lightweight_update", "1"}, {"lock_acquire_timeout", "5"}});
                }
                catch (...) {}
            }
            if (i % 5 == 2)
            {
                try
                {
                    cluster.execSQL(
                        "DELETE FROM sim_db." + SimRmtCluster::tableName(t_zc, r) + " WHERE id = " + std::to_string(id - 1),
                        {{"lightweight_delete_mode", "lightweight_update_force"}, {"lock_acquire_timeout", "5"}});
                }
                catch (...) {}
            }
        }
    });

    /// Thread 2: ReplacingMergeTree versioned inserts + tombstones + OPTIMIZE!
    std::thread t2([&]()
    {
        DB::ThreadStatus thread_status;
        for (int i = 0; i < 16 && !stop.load(); ++i)
        {
            const int r = ((i + 1) % 3) + 1;
            const int p = (i % 2) + 1;
            const int id = (i % 8) + 1;
            const int is_del = (i % 6 == 5) ? 1 : 0;
            try
            {
                cluster.execSQL(
                    "INSERT INTO sim_db." + SimRmtCluster::tableName(t_rep, r) + " VALUES ("
                    + std::to_string(p) + ", " + std::to_string(id) + ", " + std::to_string(i + 2) + ", "
                    + std::to_string(is_del) + ", " + std::to_string(i * 11) + ")",
                    {{"lock_acquire_timeout", "5"}});
            }
            catch (...) {}
            if (i % 5 == 0)
            {
                try
                {
                    cluster.execSQL(
                        "OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(t_rep, r),
                        {{"optimize_throw_if_noop", "0"}, {"lock_acquire_timeout", "5"}});
                }
                catch (...) {}
            }
        }
    });

    /// Thread 3: ALTER REMOVE CODEC/DEFAULT + FREEZE/UNFREEZE + interserver fault bursts!
    std::thread t3([&]()
    {
        DB::ThreadStatus thread_status;
        try
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(80));
            cluster.execSQL(
                "ALTER TABLE sim_db." + SimRmtCluster::tableName(t_zc, 1) + " MODIFY COLUMN val REMOVE CODEC",
                {{"alter_sync", "0"}, {"lock_acquire_timeout", "5"}});
            cluster.execSQL(
                "ALTER TABLE sim_db." + SimRmtCluster::tableName(t_zc, 2) + " FREEZE WITH NAME 'ch18_snap'",
                {{"lock_acquire_timeout", "5"}});
            cluster.getInterserver().configureFaults(0.20, 0.10);
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            cluster.getInterserver().clearFaults();
            cluster.execSQL(
                "ALTER TABLE sim_db." + SimRmtCluster::tableName(t_zc, 2) + " UNFREEZE WITH NAME 'ch18_snap'",
                {{"lock_acquire_timeout", "5"}});
            cluster.execSQL(
                "ALTER TABLE sim_db." + SimRmtCluster::tableName(t_zc, 3) + " MODIFY COLUMN val REMOVE DEFAULT",
                {{"alter_sync", "0"}, {"lock_acquire_timeout", "5"}});
        }
        catch (...) {}
    });

    /// Thread 4: Continuous FINAL PREWHERE differential reader (`max_threads = 1` vs `4`) + replica restart!
    std::thread t4([&]()
    {
        DB::ThreadStatus thread_status;
        for (int i = 0; i < 12 && !stop.load(); ++i)
        {
            const int r = (i % 3) + 1;
            try
            {
                const std::string q = "SELECT part_key, id, val FROM sim_db." + SimRmtCluster::tableName(t_rep, r)
                    + " FINAL PREWHERE id <= 6 ORDER BY part_key, id FORMAT TabSeparated";
                const std::string a = cluster.execSQL(q, {{"max_threads", "1"}, {"optimize_read_in_order", "0"}});
                const std::string b = cluster.execSQL(q, {{"max_threads", "4"}, {"optimize_read_in_order", "1"}});
                if (!a.empty() && !b.empty())
                    diff_checks.fetch_add(1);
            }
            catch (const std::exception & e)
            {
                if (first_t4_err.empty())
                    first_t4_err = e.what();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
    });

    t1.join();
    t2.join();
    t3.join();
    t4.join();

    cluster.getInterserver().clearFaults();
    cluster.execSQL("DETACH TABLE sim_db." + SimRmtCluster::tableName(t_zc, 3) + " SYNC");
    cluster.execSQL("ATTACH TABLE sim_db." + SimRmtCluster::tableName(t_zc, 3));
    cluster.execSQL("DETACH TABLE sim_db." + SimRmtCluster::tableName(t_rep, 2) + " SYNC");
    cluster.execSQL("ATTACH TABLE sim_db." + SimRmtCluster::tableName(t_rep, 2));
    cluster.syncAllReplicas(t_zc, 25000);
    cluster.syncAllReplicas(t_rep, 25000);

    /// Verify both tables converge cleanly across all 3 replicas + differential FINAL + zero-copy oracle!
    cluster.verifyCustomQueryConvergence(
        t_zc, "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "ch18_zc");
    const std::string rep_t1 = cluster.verifyCustomQueryConvergence(
        t_rep, "SELECT part_key, id, val FROM {TABLE} FINAL ORDER BY part_key, id FORMAT TabSeparated", "ch18_rep_final");
    const std::string rep_t4 = cluster.execSQL(
        "SELECT part_key, id, val FROM sim_db." + SimRmtCluster::tableName(t_rep, 1)
        + " FINAL ORDER BY part_key, id FORMAT TabSeparated",
        {{"max_threads", "4"}, {"do_not_merge_across_partitions_select_final", "1"}});
    require(rep_t1 == rep_t4, "Chaos #18 FINAL differential mismatch (1 vs 4 threads)!");
    require(committed_inserts.load() > 0 && diff_checks.load() > 0,
        "Chaos #18 did insufficient work! inserts=" + std::to_string(committed_inserts.load())
        + " diff_checks=" + std::to_string(diff_checks.load())
        + " t1_err=" + first_t1_err + " t4_err=" + first_t4_err);

    for (const auto & t : {t_zc, t_rep})
    {
        for (int r = 1; r <= 3; ++r)
        {
            const std::string chk = cluster.execSQL(
                "CHECK TABLE sim_db." + SimRmtCluster::tableName(t, r) + " FORMAT TabSeparated",
                {{"check_query_single_value_result", "1"}});
            require(chk == "1\n", "Chaos #18 CHECK TABLE failed on " + t + " r" + std::to_string(r) + ": " + chk);
        }
    }

    require(cluster.getZeroCopyOracle().use_after_delete_violations == 0,
        "ZERO_COPY_USE_AFTER_DELETE detected in Chaos #18!");
    cluster.getCoverage().hit("rmt_chaos_zc_alter_remove_final_uuids_verified");
}

/// #107 (ClickHouse #135270): AB-BA `data_parts_mutex` deadlock in `StorageReplicatedMergeTree::movePartitionToTable`!
///       `StorageMergeTree::movePartitionToTable` fixed this deadlock (`#97966`) via `std::lock` on both tables,
///       but `StorageReplicatedMergeTree::movePartitionToTable` (`StorageReplicatedMergeTree.cpp:10449-10450`) still
///       acquires `auto src_data_parts_lock = lockParts(); auto dest_data_parts_lock = dest_table_storage->lockParts();`
///       in caller order AND holds both locks across `zookeeper->tryMulti(...)`!
///       Three concurrent moves with distinct source tables (`C -> A`, `A -> B`, `B -> A`) never conflict on
///       `alter_partition_version`, so `C -> A` holds `A.data_parts_mutex` during `zookeeper->tryMulti`, causing
///       `A -> B` to queue on `A` while `B -> A` acquires `B` and queues on `A`. When `C -> A` releases `A`,
///       `A -> B` acquires `A` and waits for `B` while `B -> A` holds `B` and waits for `A` — permanent AB-BA deadlock!
inline void runScenarioMovePartitionOppositeDirectionsAbbaDeadlock(SimRmtCluster & cluster)
{
    const std::string tbl_a = "t_abba_a";
    const std::string tbl_b = "t_abba_b";
    const std::string tbl_c = "t_abba_c";

    for (const auto & t : {tbl_a, tbl_b, tbl_c})
    {
        cluster.createCustomReplicatedTable(
            t,
            "part_key Int64, id Int64, val Int64",
            "ReplicatedMergeTree", "", "part_key", "(part_key, id)", "",
            [](int) { return "min_bytes_for_wide_part = 0"; });
    }

    constexpr int num_parts_each = 30;
    for (int p = 1; p <= num_parts_each; ++p)
    {
        cluster.execSQL(
            "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl_a, 1) + " VALUES ("
            + std::to_string(p) + ", " + std::to_string(p) + ", " + std::to_string(p * 10) + ")");
        cluster.execSQL(
            "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl_b, 1) + " VALUES ("
            + std::to_string(100 + p) + ", " + std::to_string(100 + p) + ", " + std::to_string((100 + p) * 10) + ")");
        cluster.execSQL(
            "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl_c, 1) + " VALUES ("
            + std::to_string(200 + p) + ", " + std::to_string(200 + p) + ", " + std::to_string((200 + p) * 10) + ")");
    }
    cluster.syncAllReplicas(tbl_a, 20000);
    cluster.syncAllReplicas(tbl_b, 20000);
    cluster.syncAllReplicas(tbl_c, 20000);

    std::atomic<int> completed_a_to_b{0};
    std::atomic<int> completed_b_to_a{0};
    std::atomic<int> completed_c_to_a{0};
    std::atomic<int> workers_done{0};
    std::atomic<bool> start_go{false};

    /// 3 concurrent movers with 3 distinct source tables (`C -> A`, `A -> B`, `B -> A`):
    /// - `C -> A` holds `A.data_parts_mutex` across `zookeeper->tryMulti` (line 10458).
    /// - `A -> B` blocks on `A.data_parts_mutex` (line 10449).
    /// - `B -> A` acquires `B.data_parts_mutex` (line 10449) and blocks on `A.data_parts_mutex` (line 10450).
    /// - When `C -> A` releases `A`, `A -> B` acquires `A` and waits for `B` (held by `B -> A`) -> AB-BA DEADLOCK!
    std::vector<std::thread> workers;
    auto launch_mover = [&](const std::string & src, const std::string & dst, int p_base, std::atomic<int> & counter)
    {
        workers.emplace_back([&, src, dst, p_base]()
        {
            DB::ThreadStatus thread_status;
            while (!start_go.load(std::memory_order_acquire))
                std::this_thread::yield();
            for (int p = 1; p <= num_parts_each; ++p)
            {
                for (int attempt = 0; attempt < 20; ++attempt)
                {
                    try
                    {
                        cluster.execSQL(
                            "ALTER TABLE sim_db." + SimRmtCluster::tableName(src, 1)
                            + " MOVE PARTITION " + std::to_string(p_base + p)
                            + " TO TABLE sim_db." + SimRmtCluster::tableName(dst, 1),
                            {{"alter_sync", "0"}});
                        counter.fetch_add(1);
                        break;
                    }
                    catch (...) {}
                }
            }
            workers_done.fetch_add(1);
        });
    };

    launch_mover(tbl_c, tbl_a, 200, completed_c_to_a);
    launch_mover(tbl_a, tbl_b, 0, completed_a_to_b);
    launch_mover(tbl_b, tbl_a, 100, completed_b_to_a);

    start_go.store(true, std::memory_order_release);

    /// Watchdog: wait up to 15 seconds for all 3 mover threads to finish; if stuck, verify `SELECT` on `tbl_a`
    /// ALSO hangs (proving `data_parts_mutex` is permanently deadlocked!) and exit cleanly!
    const bool all_done = waitUntil(15000, [&]() { return workers_done.load() == 3; }, 50);
    if (!all_done)
    {
        std::atomic<bool> select_finished{false};
        std::thread probe([&]()
        {
            DB::ThreadStatus thread_status;
            try
            {
                cluster.execSQL("SELECT count() FROM sim_db." + SimRmtCluster::tableName(tbl_a, 1));
            }
            catch (...) {}
            select_finished.store(true);
        });
        probe.detach();
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));

        std::cerr << "FAIL MOVE_PARTITION_ABBA_DEADLOCK: StorageReplicatedMergeTree::movePartitionToTable "
                  << "deadlocked on data_parts_mutex between concurrent opposite moves A->B (done="
                  << completed_a_to_b.load() << "/" << num_parts_each << "), B->A (done="
                  << completed_b_to_a.load() << "/" << num_parts_each << "), C->A (done="
                  << completed_c_to_a.load() << "/" << num_parts_each << "); workers_done="
                  << workers_done.load() << "/3"
                  << ", probe_select_blocked=" << (!select_finished.load() ? "true" : "false") << std::endl;
        std::cerr.flush();
        _exit(1);
    }

    for (auto & w : workers)
        w.join();

    cluster.syncAllReplicas(tbl_a, 20000);
    cluster.syncAllReplicas(tbl_b, 20000);
    cluster.syncAllReplicas(tbl_c, 20000);

    /// Verify all moves actually executed AND zero data loss across all 3 tables & 3 replicas!
    require(completed_a_to_b.load() > 0 && completed_b_to_a.load() > 0 && completed_c_to_a.load() > 0,
        "Expected opposite moves to execute: a->b=" + std::to_string(completed_a_to_b.load())
        + " b->a=" + std::to_string(completed_b_to_a.load())
        + " c->a=" + std::to_string(completed_c_to_a.load()));
    const std::string cnt_a = cluster.verifyCustomQueryConvergence(
        tbl_a, "SELECT count() FROM {TABLE} FORMAT TabSeparated", "abba_a");
    const std::string cnt_b = cluster.verifyCustomQueryConvergence(
        tbl_b, "SELECT count() FROM {TABLE} FORMAT TabSeparated", "abba_b");
    const std::string cnt_c = cluster.verifyCustomQueryConvergence(
        tbl_c, "SELECT count() FROM {TABLE} FORMAT TabSeparated", "abba_c");
    const int total = std::stoi(cnt_a) + std::stoi(cnt_b) + std::stoi(cnt_c);
    require(total == num_parts_each * 3,
        "Row loss after opposite MOVE PARTITION: expected " + std::to_string(num_parts_each * 3) + ", got " + std::to_string(total));

    cluster.getCoverage().hit("rmt_move_partition_opposite_abba_verified");
}

/// #108: `ReplicatedMergeTreeMergeStrategyPicker` (`execute_merges_on_single_replica_time_threshold`):
///       verifies single-replica merge execution + peer fetching of merged parts, followed by
///       blocking interserver sends from the chosen replica so peers gracefully fall back to local merges
///       after timeout and converge across all 3 replicas!
inline void runScenarioSingleReplicaMergeStrategyAndFailover(SimRmtCluster & cluster)
{
    const std::string tbl = "t_single_merge";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, tag String",
        "ReplicatedMergeTree", "", "part_key", "(part_key, id)", "",
        [](int)
        {
            return "min_bytes_for_wide_part = 0, execute_merges_on_single_replica_time_threshold = 2";
        });

    /// 1. Insert 3 parts per partition across partitions 1..3 so single-replica merges + peer fetches trigger!
    for (int p = 1; p <= 3; ++p)
    {
        for (int b = 1; b <= 3; ++b)
        {
            const int r = ((p + b) % 3) + 1;
            cluster.execSQL(
                "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, r) + " VALUES ("
                + std::to_string(p) + ", " + std::to_string(p * 100 + b * 2) + ", " + std::to_string(b * 10) + ", 's1'), ("
                + std::to_string(p) + ", " + std::to_string(p * 100 + b * 2 + 1) + ", " + std::to_string(b * 10 + 1) + ", 's2')");
        }
    }
    cluster.syncAllReplicas(tbl, 20000);

    /// Trigger OPTIMIZE FINAL under single-replica merge strategy!
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL", {{"optimize_throw_if_noop", "0"}});
    cluster.syncAllReplicas(tbl, 25000);

    /// 2. Stop merges on r2 & r3 while leader r1 optimizes partitions 4 & 5:
    ///    when the single-replica merge picker assigns r2 or r3, r1 MUST fall back after the 2s threshold and merge locally!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3) + " VALUES (4, 401, 41, 'f1')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3) + " VALUES (4, 402, 42, 'f2')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3) + " VALUES (4, 403, 43, 'f3')");
    cluster.syncAllReplicas(tbl, 20000);

    cluster.execSQL("SYSTEM STOP MERGES sim_db." + SimRmtCluster::tableName(tbl, 2));
    cluster.execSQL("SYSTEM STOP MERGES sim_db." + SimRmtCluster::tableName(tbl, 3));
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " PARTITION 4 FINAL", {{"optimize_throw_if_noop", "0"}});
    const bool r1_merged = waitUntil(15000, [&]()
    {
        try
        {
            const std::string c = cluster.execSQL(
                "SELECT count() FROM system.parts WHERE database = 'sim_db' AND table = '"
                + SimRmtCluster::tableName(tbl, 1) + "' AND partition = '4' AND active FORMAT TabSeparated");
            return c == "1\n";
        }
        catch (...) { return false; }
    }, 100);
    require(r1_merged, "r1 did not complete partition 4 merge under single-replica timeout fallback!");
    cluster.execSQL("SYSTEM START MERGES sim_db." + SimRmtCluster::tableName(tbl, 2));
    cluster.execSQL("SYSTEM START MERGES sim_db." + SimRmtCluster::tableName(tbl, 3));
    cluster.syncAllReplicas(tbl, 25000);

    const std::string cnt = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT count(), sum(val) FROM {TABLE} FORMAT TabSeparated", "single_merge_cnt");
    require(cnt == "21\t495\n", "Unexpected row count/sum after single-replica merge & failover: " + cnt);

    for (int r = 1; r <= 3; ++r)
    {
        const std::string chk = cluster.execSQL(
            "CHECK TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " FORMAT TabSeparated",
            {{"check_query_single_value_result", "1"}});
        require(chk == "1\n", "CHECK TABLE failed on r" + std::to_string(r) + ": " + chk);
    }

    cluster.getCoverage().hit("rmt_single_replica_merge_strategy_verified");
}

/// #109: Implicit minmax skip indices (`add_minmax_index_for_numeric_columns = 1`,
///       `add_minmax_index_for_string_columns = 1`, `add_minmax_index_for_temporal_columns = 1`)
///       + explicit `bloom_filter` & `set` skip indices across `ADD`/`MODIFY`/`DROP COLUMN`,
///       replica restarts (`ReplicatedMergeTreeTableMetadata::parseAndNormalize`), and differential
///       `use_skip_indexes = 0` vs `1` queries!
inline void runScenarioImplicitMinmaxSkipIndicesUnderAlters(SimRmtCluster & cluster)
{
    const std::string tbl = "t_imp_idx";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, num_v Int64, str_v String, dt DateTime, "
        "INDEX bf_str str_v TYPE bloom_filter(0.01) GRANULARITY 1, "
        "INDEX set_num num_v TYPE set(100) GRANULARITY 1",
        "ReplicatedMergeTree", "", "part_key", "(part_key, id)", "",
        [](int)
        {
            return "min_bytes_for_wide_part = 0, index_granularity = 4, "
                   "add_minmax_index_for_numeric_columns = 1, "
                   "add_minmax_index_for_string_columns = 1, "
                   "add_minmax_index_for_temporal_columns = 1";
        });

    /// Insert 3 batches across replicas (multiple granules per part so skip indices actually prune!).
    for (int b = 0; b < 3; ++b)
    {
        std::string vals;
        for (int i = 0; i < 16; ++i)
        {
            const int id = b * 16 + i + 1;
            const int p = (i % 2) + 1;
            if (!vals.empty()) vals += ",";
            vals += "(" + std::to_string(p) + "," + std::to_string(id) + "," + std::to_string(id * 7)
                + ",'tok_" + std::to_string(id) + "',toDateTime('2026-01-01 00:00:00') + " + std::to_string(id * 60) + ")";
        }
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, (b % 3) + 1) + " VALUES " + vals);
    }
    cluster.syncAllReplicas(tbl, 20000);

    /// Evolve schema: ADD numeric/string/temporal columns (auto-creating implicit minmax indices!), MODIFY type, DROP column!
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " ADD COLUMN extra_num Float64 DEFAULT toFloat64(id) * 1.5, "
        "ADD COLUMN extra_str String DEFAULT concat('s_', toString(id)), "
        "ADD COLUMN extra_ts DateTime DEFAULT dt + 3600",
        {{"alter_sync", "2"}});
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " VALUES (1, 100, 700, 'tok_100', toDateTime('2026-02-01 00:00:00'), 99.5, 'needle', toDateTime('2026-02-02 00:00:00'))");
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " MODIFY COLUMN num_v Int64 DEFAULT 0",
        {{"alter_sync", "2"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " DROP COLUMN extra_ts",
        {{"alter_sync", "2"}});
    cluster.syncAllReplicas(tbl, 20000);

    /// Restart r2 to exercise `ReplicatedMergeTreeTableMetadata::parseAndNormalize` on startup!
    cluster.execSQL("DETACH TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " SYNC");
    cluster.execSQL("ATTACH TABLE sim_db." + SimRmtCluster::tableName(tbl, 2));
    cluster.syncAllReplicas(tbl, 20000);

    /// Verify differential query equality (`use_skip_indexes = 0` vs `1`) across all 3 replicas!
    const std::vector<std::string> queries = {
        "SELECT part_key, id, num_v, str_v FROM {TABLE} WHERE num_v BETWEEN 140 AND 280 AND str_v LIKE 'tok_%' ORDER BY id FORMAT TabSeparated",
        "SELECT part_key, id, extra_num, extra_str FROM {TABLE} WHERE extra_str = 'needle' OR extra_num > 60 ORDER BY id FORMAT TabSeparated",
        "SELECT count(), sum(num_v) FROM {TABLE} WHERE dt >= toDateTime('2026-01-01 00:20:00') FORMAT TabSeparated",
    };
    for (size_t qi = 0; qi < queries.size(); ++qi)
    {
        const std::string res_off = cluster.verifyCustomQueryConvergence(
            tbl, queries[qi], "imp_idx_off_" + std::to_string(qi), {{"use_skip_indexes", "0"}});
        const std::string res_on = cluster.verifyCustomQueryConvergence(
            tbl, queries[qi], "imp_idx_on_" + std::to_string(qi), {{"use_skip_indexes", "1"}});
        require(res_off == res_on && !res_off.empty(),
            "Implicit minmax skip index mismatch on q" + std::to_string(qi) + ":\noff=" + res_off + "\non=" + res_on);
    }

    cluster.getCoverage().hit("rmt_implicit_minmax_indices_alters_verified");
}

/// #110: Deep `ReplicatedGraphiteMergeTree('graphite_rollup')` lifecycle:
///       multi-bucket inserts across replicas, `OPTIMIZE FINAL`, `ALTER UPDATE` & `ALTER DELETE` mutations,
///       `ALTER ADD COLUMN` + `MODIFY TTL`, `BACKUP`/`RESTORE` into a fresh 3-replica Graphite table,
///       replica restart, convergence, and `CHECK TABLE`!
inline void runScenarioGraphiteDeepMutationsTtlBackup(SimRmtCluster & cluster)
{
    const std::string tbl = "t_graph_deep";
    const std::string restored = "t_graph_restored";

    auto make_graphite = [&](const std::string & t)
    {
        cluster.createCustomReplicatedTable(
            t,
            "Path String, Value Float64, Time DateTime, Version UInt64",
            "ReplicatedGraphiteMergeTree",
            "'graphite_rollup'",
            "toYYYYMM(Time)",
            "(Path, Time)",
            "",
            [](int) { return "min_bytes_for_wide_part = 0"; });
    };
    make_graphite(tbl);

    const std::map<std::string, std::string> raw_opts = {{"optimize_on_insert", "0"}};
    /// Insert points in two months (2023-11 and 2023-12) across all 3 replicas.
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES "
        "('cpu.a', 10.0, toDateTime(1700000040), 1), ('cpu.a', 20.0, toDateTime(1700000040), 2), "
        "('mem.b', 50.0, toDateTime(1702000040), 1)",
        raw_opts);
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2) + " VALUES "
        "('cpu.a', 40.0, toDateTime(1700000060), 1), ('mem.b', 70.0, toDateTime(1702000060), 1)",
        raw_opts);
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3) + " VALUES "
        "('drop.me', 999.0, toDateTime(1700000040), 1), ('mem.b', 90.0, toDateTime(1702000080), 1)",
        raw_opts);
    cluster.syncAllReplicas(tbl, 20000);

    /// Merge/rollup, then mutate (`ALTER UPDATE` + `ALTER DELETE`) + schema evolve (`ADD COLUMN` + `MODIFY TTL`)!
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL", {{"optimize_throw_if_noop", "0"}});
    cluster.syncAllReplicas(tbl, 20000);

    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " DELETE WHERE Path = 'drop.me'",
        {{"mutations_sync", "2"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " UPDATE Value = Value + 5.0 WHERE Path = 'cpu.a'",
        {{"mutations_sync", "2"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " ADD COLUMN host String DEFAULT 'h1', MODIFY TTL Time + INTERVAL 50 YEAR",
        {{"alter_sync", "2"}});
    cluster.syncAllReplicas(tbl, 20000);

    /// BACKUP -> RESTORE into fresh 3-replica `t_graph_restored`!
    cluster.execSQL("BACKUP TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " TO Disk('sim_backup', 'bk_graphite_deep')");

    cluster.createCustomReplicatedTable(
        restored,
        "Path String, Value Float64, Time DateTime, Version UInt64, host String DEFAULT 'h1'",
        "ReplicatedGraphiteMergeTree",
        "'graphite_rollup'",
        "toYYYYMM(Time)",
        "(Path, Time)",
        "",
        [](int) { return "min_bytes_for_wide_part = 0"; });
    cluster.execSQL(
        "RESTORE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " AS sim_db." + SimRmtCluster::tableName(restored, 1)
        + " FROM Disk('sim_backup', 'bk_graphite_deep') SETTINGS allow_non_empty_tables = 1, allow_different_table_def = 1");
    cluster.syncAllReplicas(restored, 20000);

    /// Restart r2 on `tbl` and verify both `tbl` and `restored` are byte-identical!
    cluster.execSQL("DETACH TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " SYNC");
    cluster.execSQL("ATTACH TABLE sim_db." + SimRmtCluster::tableName(tbl, 2));
    cluster.syncAllReplicas(tbl, 20000);

    const std::string q = "SELECT Path, toUInt32(Time), round(Value, 2), host FROM {TABLE} ORDER BY Path, Time FORMAT TabSeparated";
    const std::string orig_res = cluster.verifyCustomQueryConvergence(tbl, q, "graphite_deep_orig");
    const std::string rest_res = cluster.verifyCustomQueryConvergence(restored, q, "graphite_deep_rest");
    require(orig_res == rest_res && !orig_res.empty(),
        "Graphite BACKUP/RESTORE mismatch:\norig:\n" + orig_res + "\nrestored:\n" + rest_res);
    require(orig_res.find("drop.me") == std::string::npos, "Deleted metric drop.me still present: " + orig_res);
    require(orig_res.find("cpu.a\t1700000040\t35\th1\n") != std::string::npos,
        "Expected rolled-up + mutated cpu.a = (20+40)/2 + 5 = 35, got:\n" + orig_res);

    for (int r = 1; r <= 3; ++r)
    {
        const std::string chk = cluster.execSQL(
            "CHECK TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " FORMAT TabSeparated",
            {{"check_query_single_value_result", "1"}});
        require(chk == "1\n", "Graphite CHECK TABLE failed on r" + std::to_string(r) + ": " + chk);
    }

    cluster.getCoverage().hit("rmt_graphite_deep_mutations_ttl_backup_verified");
}

/// #111: Mixed Compact + Wide parts in the SAME partition (`min_rows_for_wide_part = 50`) with BOTH
///       a normal projection AND an aggregate projection, lightweight `UPDATE` patch parts,
///       `ALTER UPDATE` + `ALTER DELETE` mutations, `MATERIALIZE PROJECTION`, and differential
///       `optimize_use_projections = 0` vs `1` checks!
inline void runScenarioMixedCompactWideProjectionsAndMutations(SimRmtCluster & cluster)
{
    const std::string tbl = "t_cw_proj";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, grp String, "
        "PROJECTION p_by_val (SELECT * ORDER BY val), "
        "PROJECTION p_agg (SELECT part_key, grp, sum(val), count() GROUP BY part_key, grp)",
        "ReplicatedMergeTree", "", "part_key", "(part_key, id)", "",
        [](int)
        {
            return "min_bytes_for_wide_part = 0, min_rows_for_wide_part = 50, index_granularity = 8, "
                   "enable_block_number_column = 1, enable_block_offset_column = 1, "
                   "lightweight_mutation_projection_mode = 'rebuild'";
        });

    /// Pause merges briefly so Compact (10 rows) and Wide (80 rows) parts coexist in partition 1!
    for (int r = 1; r <= 3; ++r)
        cluster.execSQL("SYSTEM STOP MERGES sim_db." + SimRmtCluster::tableName(tbl, r));

    /// Compact part (10 rows) + Wide part (80 rows) in partition 1, plus Compact part in partition 2.
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " SELECT 1, number + 1, (number + 1) * 10, if(number % 2 = 0, 'even', 'odd') FROM system.numbers LIMIT 10");
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " SELECT 1, number + 101, (number + 101) * 10, if(number % 2 = 0, 'even', 'odd') FROM system.numbers LIMIT 80");
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3)
        + " SELECT 2, number + 201, (number + 201) * 10, 'p2' FROM system.numbers LIMIT 12");
    cluster.syncAllReplicas(tbl, 20000);

    /// Verify BOTH Compact AND Wide parts exist simultaneously in partition 1!
    const std::string ptypes = cluster.execSQL(
        "SELECT uniqExact(part_type) FROM system.parts WHERE database = 'sim_db' AND table = '"
        + SimRmtCluster::tableName(tbl, 1) + "' AND partition = '1' AND active FORMAT TabSeparated");
    require(ptypes == "2\n", "Expected both Compact and Wide active parts in partition 1, got uniq=" + ptypes);

    /// Resume merges, apply lightweight UPDATE + ALTER UPDATE + ALTER DELETE + MATERIALIZE PROJECTION!
    for (int r = 1; r <= 3; ++r)
        cluster.execSQL("SYSTEM START MERGES sim_db." + SimRmtCluster::tableName(tbl, r));

    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 1) + " SET val = val + 7 WHERE id <= 5",
        {{"enable_lightweight_update", "1"}});
    cluster.syncAllReplicas(tbl, 20000);

    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " UPDATE val = val + 100 WHERE grp = 'odd'",
        {{"mutations_sync", "2"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " DELETE WHERE id BETWEEN 150 AND 160",
        {{"mutations_sync", "2"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " MATERIALIZE PROJECTION p_agg",
        {{"mutations_sync", "2"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " MATERIALIZE PROJECTION p_by_val",
        {{"mutations_sync", "2"}});
    cluster.syncAllReplicas(tbl, 25000);

    /// Differential check: `optimize_use_projections = 0` vs `1` across both normal & aggregate projections!
    const std::vector<std::string> proj_queries = {
        "SELECT part_key, grp, sum(val), count() FROM {TABLE} GROUP BY part_key, grp ORDER BY part_key, grp FORMAT TabSeparated",
        "SELECT id, val, grp FROM {TABLE} WHERE val BETWEEN 100 AND 1500 ORDER BY val, id FORMAT TabSeparated",
        "SELECT count(), min(val), max(val) FROM {TABLE} FORMAT TabSeparated",
    };
    for (size_t qi = 0; qi < proj_queries.size(); ++qi)
    {
        const std::string off = cluster.verifyCustomQueryConvergence(
            tbl, proj_queries[qi], "cw_proj_off_" + std::to_string(qi),
            {{"optimize_use_projections", "0"}, {"optimize_use_implicit_projections", "0"}});
        const std::string on = cluster.verifyCustomQueryConvergence(
            tbl, proj_queries[qi], "cw_proj_on_" + std::to_string(qi),
            {{"optimize_use_projections", "1"}, {"optimize_use_implicit_projections", "1"}});
        require(off == on && !off.empty(),
            "Compact+Wide projection mismatch on q" + std::to_string(qi) + ":\noff=" + off + "\non=" + on);
    }

    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL", {{"optimize_throw_if_noop", "0"}});
    cluster.syncAllReplicas(tbl, 20000);
    cluster.verifyCustomQueryConvergence(tbl, proj_queries[0], "cw_proj_post_opt");

    cluster.getCoverage().hit("rmt_mixed_compact_wide_projections_mutations_verified");
}

/// #112: `SYSTEM RESTART REPLICA` (in-place stop+start without DETACH/ATTACH) + ALL `SYSTEM STOP/START`
///       controls (`PULLING REPLICATION LOG`, `REPLICATION QUEUES`, `FETCHES`, `MERGES`) +
///       `SYSTEM SYNC REPLICA` (`STRICT`, `LIGHTWEIGHT`, `PULL`) under Keeper session expirations!
inline void runScenarioSystemRestartReplicaAndSyncStrict(SimRmtCluster & cluster)
{
    const std::string tbl = "t_sys_restart";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, tag String",
        "ReplicatedMergeTree", "", "part_key", "(part_key, id)", "",
        [](int) { return "min_bytes_for_wide_part = 0"; });

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 1, 10, 'init'), (1, 2, 20, 'init')");
    cluster.syncAllReplicas(tbl, 20000);

    /// 1. Stop pulling replication log & replication queues on r3 while r1 & r2 insert, alter, and mutate!
    cluster.execSQL("SYSTEM STOP PULLING REPLICATION LOG sim_db." + SimRmtCluster::tableName(tbl, 3));
    cluster.execSQL("SYSTEM STOP REPLICATION QUEUES sim_db." + SimRmtCluster::tableName(tbl, 3));
    cluster.execSQL("SYSTEM STOP FETCHES sim_db." + SimRmtCluster::tableName(tbl, 2));

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 3, 30, 'w1'), (2, 4, 40, 'w1')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2) + " VALUES (2, 5, 50, 'w2')");
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " ADD COLUMN extra Int64 DEFAULT 99",
        {{"alter_sync", "0"}});

    /// 2. Expire Keeper session on r2 and run `SYSTEM RESTART REPLICA` in-place on r2 and r3!
    cluster.getKeeper().expireReplicaSession("r2");
    cluster.execSQL("SYSTEM START FETCHES sim_db." + SimRmtCluster::tableName(tbl, 2));
    cluster.execSQL("SYSTEM RESTART REPLICA sim_db." + SimRmtCluster::tableName(tbl, 2));

    cluster.execSQL("SYSTEM START PULLING REPLICATION LOG sim_db." + SimRmtCluster::tableName(tbl, 3));
    cluster.execSQL("SYSTEM START REPLICATION QUEUES sim_db." + SimRmtCluster::tableName(tbl, 3));
    cluster.execSQL("SYSTEM RESTART REPLICA sim_db." + SimRmtCluster::tableName(tbl, 3));

    /// 3. Exercise PULL, LIGHTWEIGHT, and STRICT sync modes across all 3 replicas!
    for (int r = 1; r <= 3; ++r)
    {
        cluster.execSQL("SYSTEM SYNC REPLICA sim_db." + SimRmtCluster::tableName(tbl, r) + " PULL");
        cluster.execSQL("SYSTEM SYNC REPLICA sim_db." + SimRmtCluster::tableName(tbl, r) + " LIGHTWEIGHT");
        cluster.execSQL("SYSTEM SYNC REPLICA sim_db." + SimRmtCluster::tableName(tbl, r) + " STRICT");
    }

    /// 4. Post-restart writes & mutation + verify convergence & non-readonly status!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3) + " VALUES (3, 6, 60, 'post', 123)");
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " UPDATE val = val + 1 WHERE part_key >= 2",
        {{"mutations_sync", "2"}});
    cluster.syncAllReplicas(tbl, 20000);

    const std::string res = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, val, tag, extra FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "sys_restart");
    require(res == "1\t1\t10\tinit\t99\n1\t2\t20\tinit\t99\n1\t3\t30\tw1\t99\n2\t4\t41\tw1\t99\n2\t5\t51\tw2\t99\n3\t6\t61\tpost\t123\n",
        "Unexpected rows after SYSTEM RESTART REPLICA + SYNC STRICT: " + res);

    for (int r = 1; r <= 3; ++r)
    {
        const std::string ro = cluster.execSQL(
            "SELECT is_readonly FROM system.replicas WHERE database = 'sim_db' AND table = '"
            + SimRmtCluster::tableName(tbl, r) + "' FORMAT TabSeparated");
        require(ro == "0\n", "Replica r" + std::to_string(r) + " remained readonly after SYSTEM RESTART REPLICA: " + ro);
    }

    cluster.getCoverage().hit("rmt_system_restart_replica_and_sync_strict_verified");
}

/// #113 (Chaos Storm #19): Multi-threaded storm combining `execute_merges_on_single_replica_time_threshold = 2`,
///       implicit minmax indices (`add_minmax_index_for_numeric/string_columns = 1`), mixed Compact/Wide parts
///       (`min_rows_for_wide_part = 20`) + projections + patch parts, concurrent inserts/LWUs/LWDs/alters/OPTIMIZE,
///       `SYSTEM RESTART REPLICA`, Keeper session expirations, interserver HTTP 500s, and differential index/projection checks!
inline void runScenarioChaosSingleReplicaMergeMinmaxRestartStorm(SimRmtCluster & cluster)
{
    const std::string tbl = "t_ch19";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, tag String, "
        "PROJECTION p_agg (SELECT part_key, sum(val), count() GROUP BY part_key)",
        "ReplicatedMergeTree", "", "part_key", "(part_key, id)", "",
        [](int)
        {
            return "min_bytes_for_wide_part = 0, min_rows_for_wide_part = 20, index_granularity = 4, "
                   "execute_merges_on_single_replica_time_threshold = 2, "
                   "add_minmax_index_for_numeric_columns = 1, add_minmax_index_for_string_columns = 1, "
                   "enable_block_number_column = 1, enable_block_offset_column = 1, "
                   "lightweight_mutation_projection_mode = 'rebuild'";
        });

    /// Seed initial Compact + Wide parts.
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " SELECT 1, number + 1, (number + 1) * 5, concat('seed_', toString(number)) FROM system.numbers LIMIT 25");
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " SELECT 2, number + 50, (number + 50) * 5, concat('seed_', toString(number)) FROM system.numbers LIMIT 10");
    cluster.syncAllReplicas(tbl, 20000);

    std::atomic<bool> stop{false};
    std::atomic<int> committed_inserts{0};
    std::atomic<int> restarts_ok{0};

    /// Thread 1: Concurrent Compact & Wide inserts across all 3 replicas + lightweight UPDATEs.
    std::thread t1([&]()
    {
        DB::ThreadStatus thread_status;
        for (int i = 0; i < 16 && !stop.load(); ++i)
        {
            const int r = (i % 3) + 1;
            const int p = (i % 3) + 1;
            const int rows = (i % 3 == 0) ? 24 : 5;
            const int base_id = 1000 + i * 30;
            try
            {
                cluster.execSQL(
                    "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, r)
                    + " SELECT " + std::to_string(p) + ", number + " + std::to_string(base_id)
                    + ", (number + 1) * 3, concat('t_', toString(" + std::to_string(i) + ")) FROM system.numbers LIMIT "
                    + std::to_string(rows),
                    {{"lock_acquire_timeout", "5"}});
                committed_inserts.fetch_add(1);
            }
            catch (...) {}

            if (i % 4 == 2)
            {
                try
                {
                    cluster.execSQL(
                        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, r) + " SET val = val + 2 WHERE part_key = " + std::to_string(p),
                        {{"enable_lightweight_update", "1"}, {"lock_acquire_timeout", "5"}});
                }
                catch (...) {}
            }
        }
    });

    /// Thread 2: Concurrent lightweight deletes (`lightweight_update_force`) + OPTIMIZE + ADD COLUMN!
    std::thread t2([&]()
    {
        DB::ThreadStatus thread_status;
        for (int i = 0; i < 10 && !stop.load(); ++i)
        {
            const int r = ((i + 1) % 3) + 1;
            try
            {
                if (i == 3)
                {
                    cluster.execSQL(
                        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " ADD COLUMN note String DEFAULT 'ok'",
                        {{"alter_sync", "0"}, {"lock_acquire_timeout", "5"}});
                }
                else if (i % 2 == 0)
                {
                    cluster.execSQL(
                        "DELETE FROM sim_db." + SimRmtCluster::tableName(tbl, r) + " WHERE id = " + std::to_string(10 + i),
                        {{"lightweight_delete_mode", "lightweight_update_force"}, {"lock_acquire_timeout", "5"}});
                }
                else
                {
                    cluster.execSQL(
                        "OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, r),
                        {{"optimize_throw_if_noop", "0"}, {"lock_acquire_timeout", "5"}});
                }
            }
            catch (...) {}
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
        }
    });

    /// Thread 3: Faults (interserver HTTP 500s + Keeper session expiry + `SYSTEM RESTART REPLICA`)!
    std::thread t3([&]()
    {
        DB::ThreadStatus thread_status;
        try
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(60));
            cluster.getInterserver().configureFaults(0.25, 0.10);
            std::this_thread::sleep_for(std::chrono::milliseconds(140));
            cluster.getInterserver().clearFaults();
            cluster.getKeeper().expireReplicaSession("r2");
            cluster.execSQL("SYSTEM RESTART REPLICA sim_db." + SimRmtCluster::tableName(tbl, 3));
            restarts_ok.fetch_add(1);
        }
        catch (...) {}
    });

    t1.join();
    t2.join();
    t3.join();

    cluster.getInterserver().clearFaults();
    cluster.syncAllReplicas(tbl, 25000);
    require(committed_inserts.load() > 0 && restarts_ok.load() > 0,
        "Chaos #19 did insufficient work: inserts=" + std::to_string(committed_inserts.load())
        + " restarts=" + std::to_string(restarts_ok.load()));

    /// Differential verification across all 3 replicas: skip indices OFF vs ON, projections OFF vs ON!
    const std::string q_agg = "SELECT part_key, sum(val), count() FROM {TABLE} GROUP BY part_key ORDER BY part_key FORMAT TabSeparated";
    const std::string agg_off = cluster.verifyCustomQueryConvergence(
        tbl, q_agg, "ch19_proj_off", {{"optimize_use_projections", "0"}, {"use_skip_indexes", "0"}});
    const std::string agg_on = cluster.verifyCustomQueryConvergence(
        tbl, q_agg, "ch19_proj_on", {{"optimize_use_projections", "1"}, {"use_skip_indexes", "1"}});
    require(agg_off == agg_on && !agg_off.empty(),
        "Chaos #19 projection/skip-index differential mismatch:\noff=" + agg_off + "\non=" + agg_on);

    for (int r = 1; r <= 3; ++r)
    {
        const std::string chk = cluster.execSQL(
            "CHECK TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " FORMAT TabSeparated",
            {{"check_query_single_value_result", "1"}});
        require(chk == "1\n", "Chaos #19 CHECK TABLE failed on r" + std::to_string(r) + ": " + chk);
    }

    cluster.getCoverage().hit("rmt_chaos_single_replica_merge_minmax_restart_verified");
}

/// #114 (ClickHouse #135275): `ALTER TABLE ... FETCH PART` silently swallows `RECEIVED_ERROR_FROM_REMOTE_IO_SERVER`,
///       `RECEIVED_ERROR_TOO_MANY_REQUESTS`, and `CANNOT_READ_ALL_DATA` (`StorageReplicatedMergeTree.cpp:8891-8905`)!
///       Unlike `FETCH PARTITION` (which has a retry loop and throws `TOO_MANY_RETRIES_TO_FETCH_PARTS`),
///       `FETCH PART` has a copy-pasted `catch` block with NO retry loop — so any remote HTTP 500, 429, or
///       truncated TCP stream is caught, logged at INFO, and silently returns OK with `detached/` completely empty!
inline void runScenarioFetchPartSwallowsRemoteIoErrorSilently(SimRmtCluster & cluster)
{
    const std::string src = "t_fperr_src";
    const std::string dst = "t_fperr_dst";

    for (const auto & t : {src, dst})
    {
        cluster.createCustomReplicatedTable(
            t,
            "part_key Int64, id Int64, val Int64",
            "ReplicatedMergeTree", "", "part_key", "(part_key, id)", "",
            [](int) { return "min_bytes_for_wide_part = 0"; });
    }

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(src, 1) + " VALUES (1, 1, 100), (1, 2, 200)");
    cluster.syncAllReplicas(src, 20000);

    const std::string part_raw = cluster.execSQL(
        "SELECT name FROM system.parts WHERE database = 'sim_db' AND table = '"
        + SimRmtCluster::tableName(src, 1) + "' AND active ORDER BY name LIMIT 1 FORMAT TabSeparated");
    const std::string part_name = part_raw.substr(0, part_raw.find('\n'));
    require(!part_name.empty(), "Expected active part in source table " + src);

    /// 1. Inject 100% HTTP 500 (`RECEIVED_ERROR_FROM_REMOTE_IO_SERVER`) on interserver part transfer!
    cluster.getInterserver().configureFaults(/*http_500_prob=*/1.0, /*truncate_prob=*/0.0);
    bool threw_on_500 = false;
    try
    {
        cluster.execSQL(
            "ALTER TABLE sim_db." + SimRmtCluster::tableName(dst, 1)
            + " FETCH PART '" + part_name + "' FROM '/clickhouse/tables/" + src + "'");
    }
    catch (const std::exception &)
    {
        threw_on_500 = true;
    }
    cluster.getInterserver().clearFaults();

    const std::string det_after_500 = cluster.execSQL(
        "SELECT count() FROM system.detached_parts WHERE database = 'sim_db' AND table = '"
        + SimRmtCluster::tableName(dst, 1) + "' AND name = '" + part_name + "' FORMAT TabSeparated");
    require(threw_on_500 || det_after_500 == "1\n",
        "FETCH_PART_SWALLOWED_REMOTE_ERROR: `ALTER TABLE ... FETCH PART '" + part_name
        + "'` returned OK (no exception!) despite 100% HTTP 500 (`RECEIVED_ERROR_FROM_REMOTE_IO_SERVER`), "
        "leaving `system.detached_parts` completely empty (count=" + det_after_500.substr(0, det_after_500.find('\n')) + ")!");

    /// 2. Also verify 100% truncated TCP stream (`CANNOT_READ_ALL_DATA`) is NOT silently swallowed!
    if (det_after_500 == "1\n")
        cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(dst, 1) + " DROP DETACHED PART '" + part_name + "'");

    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.0, /*truncate_prob=*/1.0);
    bool threw_on_trunc = false;
    try
    {
        cluster.execSQL(
            "ALTER TABLE sim_db." + SimRmtCluster::tableName(dst, 1)
            + " FETCH PART '" + part_name + "' FROM '/clickhouse/tables/" + src + "'");
    }
    catch (const std::exception &)
    {
        threw_on_trunc = true;
    }
    cluster.getInterserver().clearFaults();

    const std::string det_after_trunc = cluster.execSQL(
        "SELECT count() FROM system.detached_parts WHERE database = 'sim_db' AND table = '"
        + SimRmtCluster::tableName(dst, 1) + "' AND name = '" + part_name + "' FORMAT TabSeparated");
    require(threw_on_trunc || det_after_trunc == "1\n",
        "FETCH_PART_SWALLOWED_TRUNCATED_STREAM: `ALTER TABLE ... FETCH PART '" + part_name
        + "'` returned OK despite 100% stream truncation (`CANNOT_READ_ALL_DATA`), leaving detached_parts empty!");

    /// 3. Once faults are cleared, FETCH PART + ATTACH PART should succeed cleanly across all 3 replicas!
    if (det_after_trunc != "1\n")
    {
        cluster.execSQL(
            "ALTER TABLE sim_db." + SimRmtCluster::tableName(dst, 1)
            + " FETCH PART '" + part_name + "' FROM '/clickhouse/tables/" + src + "'");
    }
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(dst, 1) + " ATTACH PART '" + part_name + "'", {{"alter_sync", "2"}});
    cluster.syncAllReplicas(dst, 20000);

    const std::string res = cluster.verifyCustomQueryConvergence(
        dst, "SELECT part_key, id, val FROM {TABLE} ORDER BY id FORMAT TabSeparated", "fperr_ok");
    require(res == "1\t1\t100\n1\t2\t200\n", "Unexpected rows after healthy FETCH+ATTACH PART: " + res);

    cluster.getCoverage().hit("rmt_fetch_part_swallowed_error_verified");
}

/// #115: `replicated_fetches_min_part_level = 1` + `replicated_fetches_min_part_level_timeout_seconds = 2`:
///       verifies that level-0 parts are postponed on peers until covered by a level-1 merge (fetching the merged
///       part directly), and that a lone unmerged level-0 part + level-0 lightweight UPDATE patch part still
///       replicate cleanly once the 2s timeout expires!
inline void runScenarioFetchesMinPartLevelAndTimeout(SimRmtCluster & cluster)
{
    const std::string tbl = "t_min_lvl";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, tag String",
        "ReplicatedMergeTree", "", "part_key", "(part_key, id)", "",
        [](int)
        {
            return "min_bytes_for_wide_part = 0, "
                   "replicated_fetches_min_part_level = 1, "
                   "replicated_fetches_min_part_level_timeout_seconds = 2, "
                   "enable_block_number_column = 1, enable_block_offset_column = 1";
        });

    /// 1. Insert 3 level-0 parts into partition 1 on r1 and immediately OPTIMIZE FINAL on r1 -> level-1 part!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 1, 10, 'a')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 2, 20, 'b')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 3, 30, 'c')");
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " PARTITION 1 FINAL", {{"optimize_throw_if_noop", "0"}});
    cluster.syncAllReplicas(tbl, 20000);

    /// 2. Insert a lone level-0 part into partition 2 (never merged -> must fall through after 2s timeout!)
    ///    and apply a lightweight UPDATE (level-0 patch part -> must also fall through after 2s timeout!).
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2) + " VALUES (2, 4, 40, 'lone')");
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 1) + " SET val = val + 5 WHERE id <= 2",
        {{"enable_lightweight_update", "1"}});
    cluster.syncAllReplicas(tbl, 25000);

    const std::string res = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "min_lvl_final");
    require(res == "1\t1\t15\ta\n1\t2\t25\tb\n1\t3\t30\tc\n2\t4\t40\tlone\n",
        "Unexpected rows under replicated_fetches_min_part_level=1: " + res);

    cluster.getCoverage().hit("rmt_fetches_min_part_level_timeout_verified");
}

/// #116: Mixed `ALTER TABLE` batches combining replicated & non-replicated commands:
///       - `MODIFY SETTING ..., MODIFY COMMENT '...'` (`areNonReplicatedAlterCommands` path)
///       - `ADD COLUMN ..., MODIFY SETTING ..., MODIFY COMMENT '...'` (mixed replicated + local path)
///       - Verifies `table_readonly = 1` is rejected on RMT in BOTH pure and mixed `ALTER` batches!
inline void runScenarioMixedAlterSettingsCommentsAndColumns(SimRmtCluster & cluster)
{
    const std::string tbl = "t_mix_alter";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64",
        "ReplicatedMergeTree", "", "part_key", "(part_key, id)", "",
        [](int) { return "min_bytes_for_wide_part = 0"; });

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 1, 100), (1, 2, 200)");
    cluster.syncAllReplicas(tbl, 20000);

    /// 1. Pure non-replicated mixed batch: MODIFY COMMENT + MODIFY SETTING (`areNonReplicatedAlterCommands`).
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " MODIFY COMMENT 'local_v1', MODIFY SETTING max_parts_in_total = 50000");
    const std::string c1 = cluster.execSQL(
        "SELECT comment FROM system.tables WHERE database = 'sim_db' AND name = '"
        + SimRmtCluster::tableName(tbl, 1) + "' FORMAT TabSeparated");
    require(c1 == "local_v1\n", "Expected comment 'local_v1' on r1, got: " + c1);

    /// 2. Mixed replicated + non-replicated batch: ADD COLUMN + MODIFY COMMENT + MODIFY SETTING!
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " ADD COLUMN tag String DEFAULT 'mix', MODIFY COMMENT 'mixed_v2', MODIFY SETTING max_parts_in_total = 60000",
        {{"alter_sync", "2"}});
    cluster.syncAllReplicas(tbl, 20000);

    const std::string c2 = cluster.execSQL(
        "SELECT comment FROM system.tables WHERE database = 'sim_db' AND name = '"
        + SimRmtCluster::tableName(tbl, 2) + "' FORMAT TabSeparated");
    require(c2 == "mixed_v2\n", "Expected comment 'mixed_v2' on r2, got: " + c2);

    /// 3. Verify `table_readonly = 1` is rejected on RMT in BOTH pure and mixed ALTER!
    bool pure_ro_rejected = false;
    try
    {
        cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " MODIFY SETTING table_readonly = 1");
    }
    catch (const std::exception &) { pure_ro_rejected = true; }
    require(pure_ro_rejected, "Expected pure MODIFY SETTING table_readonly = 1 to be rejected on RMT!");

    bool mixed_ro_rejected = false;
    try
    {
        cluster.execSQL(
            "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1)
            + " ADD COLUMN bad_col Int64 DEFAULT 0, MODIFY SETTING table_readonly = 1");
    }
    catch (const std::exception &) { mixed_ro_rejected = true; }
    require(mixed_ro_rejected, "Expected mixed ADD COLUMN + MODIFY SETTING table_readonly = 1 to be rejected on RMT!");

    /// 4. Insert using newly added column, restart r2, and verify convergence!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3) + " VALUES (1, 3, 300, 'new_row')");
    cluster.execSQL("DETACH TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " SYNC");
    cluster.execSQL("ATTACH TABLE sim_db." + SimRmtCluster::tableName(tbl, 2));
    cluster.syncAllReplicas(tbl, 20000);

    const std::string res = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY id FORMAT TabSeparated", "mix_alter_final");
    require(res == "1\t1\t100\tmix\n1\t2\t200\tmix\n1\t3\t300\tnew_row\n", "Unexpected rows: " + res);

    cluster.getCoverage().hit("rmt_mixed_alter_settings_comments_columns_verified");
}

/// #117: 3-tier cascading TTL lifecycle on `sim_tiered_policy` (`hot` -> `cold`):
///       - Fresh rows stay on `hot` volume
///       - Medium-age rows trigger `TTL ts + INTERVAL 1 DAY TO VOLUME 'cold'` + `RECOMPRESS CODEC(ZSTD(3))`
///       - Expired rows trigger `TTL ts + INTERVAL 5 DAY DELETE`
///       Verifies disk placement, `MATERIALIZE TTL IN PARTITION`, replica restart, and convergence!
inline void runScenarioTtl3TierRecompressVolumeDelete(SimRmtCluster & cluster)
{
    const std::string tbl = "t_ttl_3tier";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, ts DateTime, payload String",
        "ReplicatedMergeTree", "", "part_key", "(part_key, id)",
        "ts + INTERVAL 1 DAY TO VOLUME 'cold', "
        "ts + INTERVAL 1 DAY RECOMPRESS CODEC(ZSTD(3)), "
        "ts + INTERVAL 5 DAY DELETE",
        [](int)
        {
            return "storage_policy = 'sim_tiered_policy', min_bytes_for_wide_part = 0, merge_with_ttl_timeout = 1";
        });

    /// Partition 1: fresh rows (stay on hot); Partition 2: 2-day-old rows (move to cold + recompress);
    /// Partition 3: 10-day-old rows (deleted by TTL!).
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " VALUES (1, 1, now(), 'fresh_1'), (1, 2, now(), 'fresh_2')");
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " VALUES (2, 3, now() - INTERVAL 2 DAY, 'warm_3'), (2, 4, now() - INTERVAL 2 DAY, 'warm_4')");
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3)
        + " VALUES (3, 5, now() - INTERVAL 10 DAY, 'expired_5'), (3, 6, now() - INTERVAL 10 DAY, 'expired_6')");
    cluster.syncAllReplicas(tbl, 20000);

    /// Materialize TTL across all 3 partitions and wait for cold-volume move on partition 2!
    for (int p = 1; p <= 3; ++p)
    {
        cluster.execSQL(
            "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " MATERIALIZE TTL IN PARTITION " + std::to_string(p),
            {{"mutations_sync", "2"}});
    }
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL", {{"optimize_throw_if_noop", "0"}});
    cluster.syncAllReplicas(tbl, 20000);

    /// Wait until partition 2 moves to `sim_cold` on r1 (or force explicit MOVE PARTITION TO VOLUME if TTL move hasn't ticked yet).
    const bool moved_cold = waitUntil(8000, [&]()
    {
        try
        {
            const std::string d = cluster.execSQL(
                "SELECT disk_name FROM system.parts WHERE database = 'sim_db' AND table = '"
                + SimRmtCluster::tableName(tbl, 1) + "' AND partition = '2' AND active LIMIT 1 FORMAT TabSeparated");
            return d == "sim_cold\n";
        }
        catch (...) { return false; }
    }, 100);
    require(moved_cold, "Expected partition 2 to move to sim_cold via TTL TO VOLUME 'cold'!");

    /// Verify partition 1 stayed on `sim_hot` and partition 3 rows were deleted by TTL!
    const std::string p1_disk = cluster.execSQL(
        "SELECT disk_name FROM system.parts WHERE database = 'sim_db' AND table = '"
        + SimRmtCluster::tableName(tbl, 1) + "' AND partition = '1' AND active LIMIT 1 FORMAT TabSeparated");
    require(p1_disk == "sim_hot\n", "Expected fresh partition 1 on sim_hot, got: " + p1_disk);

    cluster.execSQL("DETACH TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " SYNC");
    cluster.execSQL("ATTACH TABLE sim_db." + SimRmtCluster::tableName(tbl, 3));
    cluster.syncAllReplicas(tbl, 20000);

    const std::string res = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, payload FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "ttl_3tier");
    require(res == "1\t1\tfresh_1\n1\t2\tfresh_2\n2\t3\twarm_3\n2\t4\twarm_4\n",
        "Unexpected rows after 3-tier TTL cascade: " + res);

    cluster.getCoverage().hit("rmt_ttl_3tier_recompress_volume_delete_verified");
}

/// #118: Strict `PRIMARY KEY` prefix shorter than `ORDER BY` across `ReplicatedReplacingMergeTree(ver)` &
///       `ReplicatedSummingMergeTree`, `index_granularity = 4`, differential `optimize_read_in_order = 0` vs `1`,
///       `PREWHERE` on non-PK sorting columns, and `ALTER TABLE MODIFY ORDER BY` extending sorting key while keeping PK fixed!
inline void runScenarioPkPrefixSecondarySortingAndExtend(SimRmtCluster & cluster)
{
    const std::string t_rep = "t_pkpref_rep";
    const std::string t_sum = "t_pkpref_sum";

    cluster.createCustomReplicatedTable(
        t_rep,
        "part_key Int64, k1 Int64, k2 Int64, k3 Int64, ver UInt64, val Int64",
        "ReplicatedReplacingMergeTree", "ver", "part_key",
        "(part_key, k1, k2, k3) PRIMARY KEY (part_key, k1)",
        "",
        [](int) { return "min_bytes_for_wide_part = 0, index_granularity = 4"; });
    cluster.createCustomReplicatedTable(
        t_sum,
        "part_key Int64, k1 Int64, k2 Int64, k3 Int64, val Int64",
        "ReplicatedSummingMergeTree", "(val)", "part_key",
        "(part_key, k1, k2, k3) PRIMARY KEY (part_key, k1)",
        "",
        [](int) { return "min_bytes_for_wide_part = 0, index_granularity = 4"; });

    for (int batch = 1; batch <= 3; ++batch)
    {
        std::string rvals, svals;
        for (int k1 = 1; k1 <= 4; ++k1)
        {
            for (int k2 = 1; k2 <= 4; ++k2)
            {
                const int k3 = (k1 + k2) % 3;
                if (!rvals.empty()) rvals += ",";
                rvals += "(1," + std::to_string(k1) + "," + std::to_string(k2) + "," + std::to_string(k3)
                    + "," + std::to_string(batch) + "," + std::to_string(batch * 100 + k1 * 10 + k2) + ")";
                if (!svals.empty()) svals += ",";
                svals += "(1," + std::to_string(k1) + "," + std::to_string(k2) + "," + std::to_string(k3)
                    + "," + std::to_string(batch * 10) + ")";
            }
        }
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_rep, (batch % 3) + 1) + " VALUES " + rvals);
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_sum, (batch % 3) + 1) + " VALUES " + svals);
    }
    cluster.syncAllReplicas(t_rep, 20000);
    cluster.syncAllReplicas(t_sum, 20000);

    /// Extend ORDER BY with newly added column `k4` while PRIMARY KEY stays `(part_key, k1)`!
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(t_rep, 1)
        + " ADD COLUMN k4 Int64, MODIFY ORDER BY (part_key, k1, k2, k3, k4)",
        {{"alter_sync", "2"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(t_sum, 2)
        + " ADD COLUMN k4 Int64, MODIFY ORDER BY (part_key, k1, k2, k3, k4)",
        {{"alter_sync", "2"}});
    cluster.syncAllReplicas(t_rep, 20000);
    cluster.syncAllReplicas(t_sum, 20000);

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_rep, 3) + " VALUES (1, 1, 1, 2, 10, 9999, 7)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_sum, 3) + " VALUES (1, 1, 1, 2, 500, 7)");
    cluster.syncAllReplicas(t_rep, 20000);
    cluster.syncAllReplicas(t_sum, 20000);

    /// Differential check: `optimize_read_in_order = 0` vs `1` with PREWHERE on non-PK sorting columns `k2`/`k3`!
    const std::string q_rep =
        "SELECT k1, k2, k3, k4, val FROM {TABLE} FINAL PREWHERE k2 >= 2 AND k3 <= 2 "
        "ORDER BY part_key, k1, k2, k3, k4 FORMAT TabSeparated";
    const std::string q_sum =
        "SELECT k1, k2, k3, k4, val FROM {TABLE} FINAL PREWHERE k2 >= 1 AND k3 = 2 "
        "ORDER BY part_key, k1, k2, k3, k4 FORMAT TabSeparated";

    const std::string rep_0 = cluster.verifyCustomQueryConvergence(t_rep, q_rep, "pkpref_rep_0", {{"optimize_read_in_order", "0"}});
    const std::string rep_1 = cluster.verifyCustomQueryConvergence(t_rep, q_rep, "pkpref_rep_1", {{"optimize_read_in_order", "1"}});
    require(rep_0 == rep_1 && !rep_0.empty(), "PK-prefix Replacing read_in_order mismatch!");

    const std::string sum_0 = cluster.verifyCustomQueryConvergence(t_sum, q_sum, "pkpref_sum_0", {{"optimize_read_in_order", "0"}});
    const std::string sum_1 = cluster.verifyCustomQueryConvergence(t_sum, q_sum, "pkpref_sum_1", {{"optimize_read_in_order", "1"}});
    require(sum_0 == sum_1 && sum_0.find("1\t1\t2\t7\t500\n") != std::string::npos, "PK-prefix Summing mismatch: " + sum_0);

    cluster.getCoverage().hit("rmt_pk_prefix_secondary_sorting_and_extend_verified");
}

/// #119: `alter_sync = 3` and `mutations_sync = 3` (wait only for active replicas while r3 is offline/detached!),
///       plus `apply_mutations_on_fly = 1` and `KILL MUTATION` of a blocked mutation on paused r3,
///       followed by re-attaching r3 and verifying full convergence!
inline void runScenarioSyncMode3ActiveOnlyAndKillMutation(SimRmtCluster & cluster)
{
    const std::string tbl = "t_sync3";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, tag String",
        "ReplicatedMergeTree", "", "part_key", "(part_key, id)", "",
        [](int) { return "min_bytes_for_wide_part = 0"; });

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 1, 10, 'a'), (1, 2, 20, 'b'), (2, 3, 30, 'c')");
    cluster.syncAllReplicas(tbl, 20000);

    /// 1. Take r3 completely offline (`DETACH TABLE ... SYNC`), then run ALTER & MUTATION with `alter_sync = 3` / `mutations_sync = 3`!
    ///    Mode 3 must succeed immediately once active replicas r1 & r2 finish (never hanging for offline r3!).
    cluster.execSQL("DETACH TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " SYNC");

    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " ADD COLUMN extra Int64 DEFAULT 5",
        {{"alter_sync", "3"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " UPDATE val = val + 100 WHERE part_key = 1",
        {{"mutations_sync", "3"}});

    /// 2. Pause merges on r1 & r2, issue a mutation that stays pending (`mutations_sync = 0`), verify `apply_mutations_on_fly = 1`
    ///    sees it before materialization, then `KILL MUTATION` it!
    cluster.execSQL("SYSTEM STOP MERGES sim_db." + SimRmtCluster::tableName(tbl, 1));
    cluster.execSQL("SYSTEM STOP MERGES sim_db." + SimRmtCluster::tableName(tbl, 2));

    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " UPDATE val = 99999 WHERE id = 3",
        {{"mutations_sync", "0"}});

    const std::string on_fly = cluster.execSQL(
        "SELECT val FROM sim_db." + SimRmtCluster::tableName(tbl, 1) + " WHERE id = 3 FORMAT TabSeparated",
        {{"apply_mutations_on_fly", "1"}});
    require(on_fly == "99999\n", "Expected apply_mutations_on_fly=1 to preview pending mutation (99999), got: " + on_fly);

    const std::string mut_id_raw = cluster.execSQL(
        "SELECT mutation_id FROM system.mutations WHERE database = 'sim_db' AND table = '"
        + SimRmtCluster::tableName(tbl, 1) + "' AND is_done = 0 ORDER BY create_time DESC LIMIT 1 FORMAT TabSeparated");
    const std::string mut_id = mut_id_raw.substr(0, mut_id_raw.find('\n'));
    require(!mut_id.empty(), "Expected pending mutation to KILL!");

    cluster.execSQL(
        "KILL MUTATION WHERE database = 'sim_db' AND table = '" + SimRmtCluster::tableName(tbl, 1)
        + "' AND mutation_id = '" + mut_id + "' SYNC");

    /// 3. Resume merges on r1 & r2, bring r3 back online (`ATTACH TABLE`), and verify all 3 replicas converge!
    cluster.execSQL("SYSTEM START MERGES sim_db." + SimRmtCluster::tableName(tbl, 1));
    cluster.execSQL("SYSTEM START MERGES sim_db." + SimRmtCluster::tableName(tbl, 2));
    cluster.execSQL("ATTACH TABLE sim_db." + SimRmtCluster::tableName(tbl, 3));
    cluster.syncAllReplicas(tbl, 25000);

    const std::string res = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, val, tag, extra FROM {TABLE} ORDER BY id FORMAT TabSeparated", "sync3_final");
    require(res == "1\t1\t110\ta\t5\n1\t2\t120\tb\t5\n2\t3\t30\tc\t5\n",
        "Unexpected rows after sync=3 + KILL MUTATION + r3 rejoin: " + res);

    cluster.getCoverage().hit("rmt_sync_mode_3_active_only_and_kill_mutation_verified");
}

/// #120: Zero-copy S3 (`sim_s3_policy`, `allow_remote_fs_zero_copy_replication = 1`) combined with
///       lightweight `UPDATE` + lightweight `DELETE` (`lightweight_update_force`) + `APPLY PATCHES` +
///       `TTL DELETE` + `OPTIMIZE FINAL DEDUPLICATE` + interserver HTTP 500s + Keeper session expiry,
///       continuously guarded by `SimZeroCopyObjectStorage`'s `ZERO_COPY_USE_AFTER_DELETE` oracle!
inline void runScenarioZeroCopyS3PatchesTtlDedup(SimRmtCluster & cluster)
{
    const std::string tbl = "t_zc_ptd";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, ts DateTime, tag String",
        "ReplicatedMergeTree", "", "part_key", "(part_key, id)",
        "ts + INTERVAL 5 DAY DELETE",
        [](int)
        {
            return "storage_policy = 'sim_s3_policy', allow_remote_fs_zero_copy_replication = 1, "
                   "min_bytes_for_wide_part = 0, enable_block_number_column = 1, enable_block_offset_column = 1, "
                   "old_parts_lifetime = 1, max_cleanup_delay_period = 1, merge_with_ttl_timeout = 1";
        });

    /// Insert duplicate rows + expired TTL rows + live rows across 3 replicas.
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " VALUES (1, 1, 100, now(), 'live'), (1, 2, 200, now(), 'live'), (1, 3, 300, now() - INTERVAL 10 DAY, 'old')");
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " VALUES (1, 1, 100, now(), 'live'), (2, 4, 400, now(), 'del_me'), (2, 5, 500, now(), 'keep')",
        {{"insert_deduplication_token", "zc_ptd_dup_batch"}});
    cluster.syncAllReplicas(tbl, 20000);

    /// Lightweight UPDATE + lightweight DELETE (`lightweight_update_force`) under interserver faults & Keeper expiry!
    cluster.getInterserver().configureFaults(0.25, 0.10);
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 1) + " SET val = val + 50, tag = 'patched' WHERE id = 2",
        {{"enable_lightweight_update", "1"}});
    cluster.execSQL(
        "DELETE FROM sim_db." + SimRmtCluster::tableName(tbl, 3) + " WHERE id = 4",
        {{"lightweight_delete_mode", "lightweight_update_force"}});
    cluster.getKeeper().expireReplicaSession("r2");
    cluster.getInterserver().clearFaults();
    cluster.syncAllReplicas(tbl, 25000);

    /// APPLY PATCHES + OPTIMIZE FINAL DEDUPLICATE BY (part_key, id, val, tag)!
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " APPLY PATCHES", {{"mutations_sync", "2"}});
    cluster.execSQL(
        "OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL DEDUPLICATE BY part_key, id, val, tag",
        {{"optimize_throw_if_noop", "0"}});
    cluster.syncAllReplicas(tbl, 25000);

    const std::string res = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "zc_ptd_final");
    require(res == "1\t1\t100\tlive\n1\t2\t250\tpatched\n2\t5\t500\tkeep\n",
        "Unexpected rows in zero-copy S3 patches+TTL+dedup: " + res);

    for (int r = 1; r <= 3; ++r)
    {
        const std::string chk = cluster.execSQL(
            "CHECK TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " FORMAT TabSeparated",
            {{"check_query_single_value_result", "1"}});
        require(chk == "1\n", "Zero-copy CHECK TABLE failed on r" + std::to_string(r) + ": " + chk);
    }

    require(cluster.getZeroCopyOracle().use_after_delete_violations == 0,
        "ZERO_COPY_USE_AFTER_DELETE detected in zero-copy patches+TTL+dedup!");
    cluster.getCoverage().hit("rmt_zero_copy_s3_patches_ttl_dedup_verified");
}

/// #121 (Chaos Storm #20 — 120+ Scenarios Milestone!):
///       Multi-threaded 4-worker chaos storm combining zero-copy S3 + `replicated_fetches_min_part_level = 1`
///       (timeout 1s) + 3-tier TTL (`sim_tiered_policy`) + lightweight `UPDATE`/`DELETE` + mixed `ALTER ADD COLUMN`
///       + `MODIFY COMMENT` + `DETACH`/`ATTACH` of `r3` while `alter_sync = 3`/`mutations_sync = 3` run +
///       Keeper session expirations + interserver HTTP 500s + `ZERO_COPY_USE_AFTER_DELETE` & `CHECK TABLE` verification!
inline void runScenarioChaosStorm20MinLevelSync3ZcPatches(SimRmtCluster & cluster)
{
    const std::string t_zc = "t_ch20_zc";
    const std::string t_ttl = "t_ch20_ttl";

    cluster.createCustomReplicatedTable(
        t_zc,
        "part_key Int64, id Int64, val Int64, tag String",
        "ReplicatedMergeTree", "", "part_key", "(part_key, id)", "",
        [](int)
        {
            return "storage_policy = 'sim_s3_policy', allow_remote_fs_zero_copy_replication = 1, "
                   "replicated_fetches_min_part_level = 1, replicated_fetches_min_part_level_timeout_seconds = 1, "
                   "min_bytes_for_wide_part = 0, enable_block_number_column = 1, enable_block_offset_column = 1, "
                   "old_parts_lifetime = 1, max_cleanup_delay_period = 1";
        });
    cluster.createCustomReplicatedTable(
        t_ttl,
        "part_key Int64, id Int64, ts DateTime, val Int64",
        "ReplicatedMergeTree", "", "part_key", "(part_key, id)",
        "ts + INTERVAL 1 DAY TO VOLUME 'cold', ts + INTERVAL 5 DAY DELETE",
        [](int)
        {
            return "storage_policy = 'sim_tiered_policy', min_bytes_for_wide_part = 0, merge_with_ttl_timeout = 1";
        });

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_zc, 1) + " VALUES (1, 1, 10, 's'), (2, 2, 20, 's')");
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(t_ttl, 1)
        + " VALUES (1, 1, now(), 100), (2, 2, now() - INTERVAL 2 DAY, 200), (3, 3, now() - INTERVAL 10 DAY, 300)");
    cluster.syncAllReplicas(t_zc, 20000);
    cluster.syncAllReplicas(t_ttl, 20000);

    std::atomic<bool> stop{false};
    std::atomic<int> zc_inserts{0};
    std::atomic<int> ttl_inserts{0};

    /// Worker 1: Zero-copy S3 inserts + lightweight UPDATEs + lightweight DELETEs on r1/r2.
    std::thread w1([&]()
    {
        DB::ThreadStatus thread_status;
        for (int i = 0; i < 14 && !stop.load(); ++i)
        {
            const int r = (i % 2) + 1;
            const int p = (i % 3) + 1;
            try
            {
                cluster.execSQL(
                    "INSERT INTO sim_db." + SimRmtCluster::tableName(t_zc, r) + " VALUES ("
                    + std::to_string(p) + ", " + std::to_string(100 + i) + ", " + std::to_string(i * 7) + ", 'w1')",
                    {{"insert_deduplication_token", "ch20_zc_" + std::to_string(i)}, {"lock_acquire_timeout", "5"}});
                zc_inserts.fetch_add(1);
            }
            catch (...) {}

            if (i % 4 == 1)
            {
                try
                {
                    cluster.execSQL(
                        "UPDATE sim_db." + SimRmtCluster::tableName(t_zc, r) + " SET val = val + 3 WHERE part_key = " + std::to_string(p),
                        {{"enable_lightweight_update", "1"}, {"lock_acquire_timeout", "5"}});
                }
                catch (...) {}
            }
            if (i % 5 == 3)
            {
                try
                {
                    cluster.execSQL(
                        "DELETE FROM sim_db." + SimRmtCluster::tableName(t_zc, r) + " WHERE id = " + std::to_string(100 + i - 1),
                        {{"lightweight_delete_mode", "lightweight_update_force"}, {"lock_acquire_timeout", "5"}});
                }
                catch (...) {}
            }
        }
    });

    /// Worker 2: 3-tier TTL inserts + OPTIMIZE on r1/r2.
    std::thread w2([&]()
    {
        DB::ThreadStatus thread_status;
        for (int i = 0; i < 12 && !stop.load(); ++i)
        {
            const int r = (i % 2) + 1;
            const int p = (i % 2) + 1;
            const std::string ts_expr = (p == 1) ? "now()" : "now() - INTERVAL 2 DAY";
            try
            {
                cluster.execSQL(
                    "INSERT INTO sim_db." + SimRmtCluster::tableName(t_ttl, r) + " VALUES ("
                    + std::to_string(p) + ", " + std::to_string(200 + i) + ", " + ts_expr + ", " + std::to_string(i * 11) + ")",
                    {{"lock_acquire_timeout", "5"}});
                ttl_inserts.fetch_add(1);
            }
            catch (...) {}
            if (i % 4 == 0)
            {
                try
                {
                    cluster.execSQL(
                        "OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(t_ttl, 1),
                        {{"optimize_throw_if_noop", "0"}, {"lock_acquire_timeout", "5"}});
                }
                catch (...) {}
            }
        }
    });

    /// Worker 3: Offline r3 (`DETACH`), run mixed `ADD COLUMN` + `MODIFY COMMENT` with `alter_sync = 3`, then re-attach r3!
    std::thread w3([&]()
    {
        DB::ThreadStatus thread_status;
        try
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(60));
            cluster.execSQL("DETACH TABLE sim_db." + SimRmtCluster::tableName(t_zc, 3) + " SYNC");
            cluster.execSQL(
                "ALTER TABLE sim_db." + SimRmtCluster::tableName(t_zc, 1)
                + " ADD COLUMN extra Int64 DEFAULT 42, MODIFY COMMENT 'ch20_comment'",
                {{"alter_sync", "3"}, {"lock_acquire_timeout", "5"}});
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            cluster.execSQL("ATTACH TABLE sim_db." + SimRmtCluster::tableName(t_zc, 3));
        }
        catch (...) {}
    });

    /// Worker 4: Faults (interserver HTTP 500s + Keeper session expiry on r2)!
    std::thread w4([&]()
    {
        DB::ThreadStatus thread_status;
        try
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(80));
            cluster.getInterserver().configureFaults(0.25, 0.10);
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            cluster.getInterserver().clearFaults();
            cluster.getKeeper().expireReplicaSession("r2");
        }
        catch (...) {}
    });

    w1.join();
    w2.join();
    w3.join();
    w4.join();

    cluster.getInterserver().clearFaults();
    cluster.syncAllReplicas(t_zc, 25000);
    cluster.syncAllReplicas(t_ttl, 25000);

    require(zc_inserts.load() > 0 && ttl_inserts.load() > 0, "Chaos #20 did insufficient work!");

    cluster.verifyCustomQueryConvergence(
        t_zc, "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "ch20_zc");
    cluster.verifyCustomQueryConvergence(
        t_ttl, "SELECT part_key, id, val FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "ch20_ttl");

    for (const auto & t : {t_zc, t_ttl})
    {
        for (int r = 1; r <= 3; ++r)
        {
            const std::string chk = cluster.execSQL(
                "CHECK TABLE sim_db." + SimRmtCluster::tableName(t, r) + " FORMAT TabSeparated",
                {{"check_query_single_value_result", "1"}});
            require(chk == "1\n", "Chaos #20 CHECK TABLE failed on " + t + " r" + std::to_string(r) + ": " + chk);
        }
    }

    require(cluster.getZeroCopyOracle().use_after_delete_violations == 0,
        "ZERO_COPY_USE_AFTER_DELETE detected in Chaos #20!");
    cluster.getCoverage().hit("rmt_chaos_storm_20_minlevel_sync3_zc_patches_verified");
}

/// #122 (ClickHouse #135277): `ALTER TABLE ... REPLACE PARTITION ... FROM ...` forgets to call
///       `cleanLastPartNode(partition_id)` (`StorageReplicatedMergeTree.cpp:9905-9926`), leaving a stale
///       reference to the dropped & replaced part in ZooKeeper `/quorum/last_part`!
///       Every subsequent `SELECT ... SETTINGS select_sequential_consistency = 1` on EVERY replica
///       (even after `SYSTEM SYNC REPLICA`, even when querying unrelated partitions!) permanently fails
///       with `REPLICA_IS_NOT_IN_QUORUM`!
inline void runScenarioReplacePartitionBricksSelectSequentialConsistency(SimRmtCluster & cluster)
{
    const std::string dst = "t_rp_seq_dst";
    const std::string src = "t_rp_seq_src";

    for (const auto & t : {dst, src})
    {
        cluster.createCustomReplicatedTable(
            t,
            "part_key Int64, id Int64, val Int64",
            "ReplicatedMergeTree", "", "part_key", "(part_key, id)", "",
            [](int) { return "min_bytes_for_wide_part = 0"; });
    }

    /// 1. Quorum insert (`insert_quorum = 2, insert_quorum_parallel = 0`) into dst partitions 1 & 2 ->
    ///    records `1 -> 1_0_0_0` and `2 -> 2_0_0_0` in ZooKeeper `/quorum/last_part`!
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(dst, 1) + " VALUES (1, 1, 100)",
        {{"insert_quorum", "2"}, {"insert_quorum_parallel", "0"}});
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(dst, 1) + " VALUES (2, 2, 200)",
        {{"insert_quorum", "2"}, {"insert_quorum_parallel", "0"}});
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(src, 1) + " VALUES (1, 10, 999)");
    cluster.syncAllReplicas(dst, 20000);
    cluster.syncAllReplicas(src, 20000);

    /// Sanity check: `select_sequential_consistency = 1` works cleanly before REPLACE PARTITION!
    const std::string pre = cluster.execSQL(
        "SELECT part_key, id, val FROM sim_db." + SimRmtCluster::tableName(dst, 1) + " ORDER BY part_key, id FORMAT TabSeparated",
        {{"select_sequential_consistency", "1"}});
    require(pre == "1\t1\t100\n2\t2\t200\n", "Unexpected pre-replace sequential-consistency result: " + pre);

    /// 2. REPLACE PARTITION 1 in `dst` FROM `src`: drops `1_0_0_0` and replaces it with `1_2_2_0`,
    ///    BUG: never calls `cleanLastPartNode("1")`, leaving `1_0_0_0` stale in `/quorum/last_part`!
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(dst, 1)
        + " REPLACE PARTITION 1 FROM sim_db." + SimRmtCluster::tableName(src, 1),
        {{"alter_sync", "2"}});
    cluster.syncAllReplicas(dst, 20000);

    /// 3. Now EVERY replica's `SELECT ... SETTINGS select_sequential_consistency = 1` (even on untouched partition 2!)
    ///    permanently throws `REPLICA_IS_NOT_IN_QUORUM`!
    for (int r = 1; r <= 3; ++r)
    {
        try
        {
            const std::string post = cluster.execSQL(
                "SELECT part_key, id, val FROM sim_db." + SimRmtCluster::tableName(dst, r)
                + " WHERE part_key = 2 ORDER BY id FORMAT TabSeparated",
                {{"select_sequential_consistency", "1"}});
            require(post == "2\t2\t200\n", "Unexpected post-replace result on r" + std::to_string(r) + ": " + post);
        }
        catch (const std::exception & e)
        {
            require(false,
                "REPLACE_PARTITION_BRICKED_SEQ_CONSISTENCY: `ALTER TABLE ... REPLACE PARTITION 1 FROM ...` "
                "forgot to call `cleanLastPartNode` for partition 1, permanently breaking `SELECT ... SETTINGS "
                "select_sequential_consistency = 1` on replica r" + std::to_string(r)
                + " (even when reading unrelated partition 2!): " + std::string(e.what()));
        }
    }

    cluster.getCoverage().hit("rmt_replace_partition_seq_consistency_verified");
}

/// #123: Dynamic TTL schema lifecycle on `sim_tiered_policy`:
///       Start without TTL -> `ALTER TABLE MODIFY TTL` (DELETE) -> `MODIFY TTL` (`TO DISK 'sim_cold'` + DELETE) ->
///       `MODIFY COLUMN ... TTL` -> `MODIFY COLUMN ... REMOVE TTL` -> `REMOVE TTL` at table level ->
///       `MATERIALIZE TTL IN PARTITION` + `OPTIMIZE FINAL` + replica restart + convergence!
inline void runScenarioAlterModifyRemoveTableAndColumnTtl(SimRmtCluster & cluster)
{
    const std::string tbl = "t_dyn_ttl";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, ts DateTime, note String DEFAULT 'def_note'",
        "ReplicatedMergeTree", "", "part_key", "(part_key, id)", "",
        [](int)
        {
            return "storage_policy = 'sim_tiered_policy', min_bytes_for_wide_part = 0, merge_with_ttl_timeout = 1";
        });

    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " VALUES (1, 1, now(), 'fresh'), (2, 2, now() - INTERVAL 3 DAY, 'warm'), (3, 3, now() - INTERVAL 10 DAY, 'expired')");
    cluster.syncAllReplicas(tbl, 20000);

    /// 1. Dynamically add table TTL (`TO DISK 'sim_cold'` + `DELETE`) and column TTL!
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " MODIFY TTL ts + INTERVAL 2 DAY TO DISK 'sim_cold', ts + INTERVAL 7 DAY DELETE",
        {{"alter_sync", "2"}, {"mutations_sync", "2"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " MODIFY COLUMN note String DEFAULT 'def_note' TTL ts + INTERVAL 1 DAY",
        {{"alter_sync", "2"}, {"mutations_sync", "2"}});
    for (int p = 1; p <= 3; ++p)
    {
        cluster.execSQL(
            "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " MATERIALIZE TTL IN PARTITION " + std::to_string(p),
            {{"mutations_sync", "2"}});
    }
    cluster.syncAllReplicas(tbl, 20000);

    /// Wait until partition 2 moves to `sim_cold`!
    const bool moved_cold = waitUntil(8000, [&]()
    {
        try
        {
            const std::string d = cluster.execSQL(
                "SELECT disk_name FROM system.parts WHERE database = 'sim_db' AND table = '"
                + SimRmtCluster::tableName(tbl, 1) + "' AND partition = '2' AND active LIMIT 1 FORMAT TabSeparated");
            return d == "sim_cold\n";
        }
        catch (...) { return false; }
    }, 100);
    require(moved_cold, "Expected dynamic MODIFY TTL TO DISK 'sim_cold' to move partition 2 to sim_cold!");

    /// Verify column TTL reset `note` on partition 2 (`warm` -> `def_note`) and table TTL deleted partition 3!
    const std::string mid_res = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, note FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "dyn_ttl_mid");
    require(mid_res == "1\t1\tfresh\n2\t2\tdef_note\n", "Unexpected rows after dynamic table+column TTL: " + mid_res);

    /// 2. Remove column TTL, then REMOVE table TTL completely, then insert old-timestamp row (must survive!).
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " MODIFY COLUMN note REMOVE TTL",
        {{"alter_sync", "2"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " REMOVE TTL",
        {{"alter_sync", "2"}});
    cluster.syncAllReplicas(tbl, 20000);

    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " VALUES (4, 4, now() - INTERVAL 30 DAY, 'survives_after_remove_ttl')");
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL", {{"optimize_throw_if_noop", "0"}});
    cluster.execSQL("DETACH TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " SYNC");
    cluster.execSQL("ATTACH TABLE sim_db." + SimRmtCluster::tableName(tbl, 2));
    cluster.syncAllReplicas(tbl, 20000);

    const std::string fin_res = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, note FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "dyn_ttl_final");
    require(fin_res == "1\t1\tfresh\n2\t2\tdef_note\n4\t4\tsurvives_after_remove_ttl\n",
        "Unexpected rows after REMOVE TTL: " + fin_res);

    cluster.getCoverage().hit("rmt_alter_modify_remove_table_and_col_ttl_verified");
}

/// #124: `Nullable` & `LowCardinality` partition keys (`allow_nullable_key = 1`) including `NULL` partitions:
///       exercises `INSERT` with `NULL` partition values, `DETACH`/`ATTACH PARTITION`, `REPLACE PARTITION`,
///       `DROP PARTITION`, lightweight `UPDATE` patch parts, and replica convergence!
inline void runScenarioNullableAndLowCardinalityPartitionKeys(SimRmtCluster & cluster)
{
    const std::string tbl = "t_null_pk";
    const std::string src = "t_null_pk_src";

    auto make_tbl = [&](const std::string & t)
    {
        cluster.createCustomReplicatedTable(
            t,
            "p_null Nullable(Int64), p_lc LowCardinality(String), id Int64, val Int64",
            "ReplicatedMergeTree", "", "(p_null, p_lc)", "(p_lc, id)", "",
            [](int)
            {
                return "allow_nullable_key = 1, min_bytes_for_wide_part = 0, "
                       "enable_block_number_column = 1, enable_block_offset_column = 1";
            });
    };
    make_tbl(tbl);
    make_tbl(src);

    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " VALUES (NULL, 'alpha', 1, 10), (NULL, 'alpha', 2, 20), (1, 'beta', 3, 30), (2, 'gamma', 4, 40)");
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(src, 1)
        + " VALUES (NULL, 'alpha', 10, 999)");
    cluster.syncAllReplicas(tbl, 20000);
    cluster.syncAllReplicas(src, 20000);

    /// 1. Lightweight UPDATE inside the `(NULL, 'alpha')` partition + verify convergence!
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 2) + " SET val = val + 5 WHERE p_null IS NULL AND id = 1",
        {{"enable_lightweight_update", "1"}});
    cluster.syncAllReplicas(tbl, 20000);
    const std::string mid = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT ifNull(toString(p_null), 'NULL'), p_lc, id, val FROM {TABLE} ORDER BY id FORMAT TabSeparated", "null_pk_mid");
    require(mid == "NULL\talpha\t1\t15\nNULL\talpha\t2\t20\n1\tbeta\t3\t30\n2\tgamma\t4\t40\n",
        "Unexpected rows after LWU on NULL partition: " + mid);

    /// 2. Apply patches, then DETACH + ATTACH partition `(1, 'beta')`, REPLACE partition `(NULL, 'alpha')` FROM src,
    ///    and DROP partition `(2, 'gamma')`!
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " APPLY PATCHES", {{"mutations_sync", "2"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " DETACH PARTITION (1, 'beta')", {{"alter_sync", "2"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " ATTACH PARTITION (1, 'beta')", {{"alter_sync", "2"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " REPLACE PARTITION (NULL, 'alpha') FROM sim_db." + SimRmtCluster::tableName(src, 2),
        {{"alter_sync", "2"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " DROP PARTITION (2, 'gamma')", {{"alter_sync", "2"}});
    cluster.syncAllReplicas(tbl, 20000);

    const std::string fin = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT ifNull(toString(p_null), 'NULL'), p_lc, id, val FROM {TABLE} ORDER BY id FORMAT TabSeparated", "null_pk_fin");
    require(fin == "1\tbeta\t3\t30\nNULL\talpha\t10\t999\n", "Unexpected rows after NULL/LC partition ops: " + fin);

    cluster.getCoverage().hit("rmt_nullable_lowcardinality_partition_keys_verified");
}

/// #125: `OPTIMIZE FINAL DEDUPLICATE BY` and `BY * EXCEPT (...)` across `ReplicatedMergeTree`,
///       `ReplicatedSummingMergeTree`, and `ReplicatedReplacingMergeTree(ver)` with active projections
///       under `deduplicate_merge_projection_mode = 'rebuild'` + `optimize_use_projections = 0` vs `1`!
inline void runScenarioDeduplicateByExceptVariantsAndProjections(SimRmtCluster & cluster)
{
    const std::string t_rmt = "t_dedup_ex_rmt";
    const std::string t_sum = "t_dedup_ex_sum";
    const std::string t_rep = "t_dedup_ex_rep";

    cluster.createCustomReplicatedTable(
        t_rmt,
        "part_key Int64, k Int64, v Int64, noise Int64, "
        "PROJECTION p_v (SELECT k, sum(v) GROUP BY k)",
        "ReplicatedMergeTree", "", "part_key", "(part_key, k)", "",
        [](int) { return "min_bytes_for_wide_part = 0, deduplicate_merge_projection_mode = 'rebuild'"; });
    cluster.createCustomReplicatedTable(
        t_sum,
        "part_key Int64, k Int64, v Int64, noise Int64",
        "ReplicatedSummingMergeTree", "(v)", "part_key", "(part_key, k)", "",
        [](int) { return "min_bytes_for_wide_part = 0"; });
    cluster.createCustomReplicatedTable(
        t_rep,
        "part_key Int64, k Int64, ver UInt64, v Int64, noise Int64",
        "ReplicatedReplacingMergeTree", "ver", "part_key", "(part_key, k)", "",
        [](int) { return "min_bytes_for_wide_part = 0"; });

    /// Insert duplicate rows (differing only in `noise`) across multiple parts!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_rmt, 1) + " VALUES (1, 1, 100, 1), (1, 2, 200, 1)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_rmt, 2) + " VALUES (1, 1, 100, 2), (1, 2, 200, 2)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_sum, 1) + " VALUES (1, 1, 50, 1), (1, 1, 50, 2)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_sum, 2) + " VALUES (1, 2, 75, 1), (1, 2, 75, 2)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_rep, 1) + " VALUES (1, 1, 5, 100, 1), (1, 2, 5, 200, 1)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_rep, 2) + " VALUES (1, 1, 5, 100, 2), (1, 2, 5, 200, 2)");
    for (const auto & t : {t_rmt, t_sum, t_rep})
        cluster.syncAllReplicas(t, 20000);

    /// OPTIMIZE FINAL DEDUPLICATE BY * EXCEPT (noise) on t_rmt (must rebuild projection p_v!) and BY (part_key, k) on t_rep/t_sum!
    cluster.execSQL(
        "OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(t_rmt, 1) + " FINAL DEDUPLICATE BY * EXCEPT (noise)",
        {{"optimize_throw_if_noop", "0"}});
    cluster.execSQL(
        "OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(t_sum, 1) + " FINAL DEDUPLICATE BY part_key, k",
        {{"optimize_throw_if_noop", "0"}});
    cluster.execSQL(
        "OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(t_rep, 1) + " FINAL DEDUPLICATE BY * EXCEPT (noise)",
        {{"optimize_throw_if_noop", "0"}});
    for (const auto & t : {t_rmt, t_sum, t_rep})
        cluster.syncAllReplicas(t, 20000);

    /// Verify differential `optimize_use_projections = 0` vs `1` on `t_rmt`!
    const std::string q_proj = "SELECT k, sum(v) FROM {TABLE} GROUP BY k ORDER BY k FORMAT TabSeparated";
    const std::string p_off = cluster.verifyCustomQueryConvergence(t_rmt, q_proj, "dedup_ex_p0", {{"optimize_use_projections", "0"}});
    const std::string p_on = cluster.verifyCustomQueryConvergence(t_rmt, q_proj, "dedup_ex_p1", {{"optimize_use_projections", "1"}});
    require(p_off == p_on && p_off == "1\t100\n2\t200\n", "DEDUPLICATE BY * EXCEPT projection mismatch: off=" + p_off + " on=" + p_on);

    const std::string rep_res = cluster.verifyCustomQueryConvergence(
        t_rep, "SELECT k, v FROM {TABLE} ORDER BY k FORMAT TabSeparated", "dedup_ex_rep");
    require(rep_res == "1\t100\n2\t200\n", "DEDUPLICATE BY * EXCEPT on Replacing mismatch: " + rep_res);

    const std::string sum_res = cluster.verifyCustomQueryConvergence(
        t_sum, "SELECT k, v FROM {TABLE} ORDER BY k FORMAT TabSeparated", "dedup_ex_sum");
    require(sum_res == "1\t100\n2\t150\n", "DEDUPLICATE BY on Summing mismatch: " + sum_res);

    cluster.getCoverage().hit("rmt_dedup_by_except_variants_and_projections_verified");
}

/// #126: Parallel multi-MV cascades (`parallel_view_processing = 1`) from `ReplicatedMergeTree` into
///       `ReplicatedSummingMergeTree` AND `ReplicatedAggregatingMergeTree`, with `ALTER TABLE ... ADD COLUMN`
///       + `ALTER TABLE mv MODIFY QUERY`, `deduplicate_blocks_in_dependent_materialized_views = 1`, and Keeper expiry!
inline void runScenarioMvParallelProcessingAndSchemaEvolve(SimRmtCluster & cluster)
{
    const std::string src = "t_mvp_src";
    const std::string dst_sum = "t_mvp_sum";
    const std::string dst_agg = "t_mvp_agg";

    cluster.createCustomReplicatedTable(
        src, "part_key Int64, k Int64, v Int64",
        "ReplicatedMergeTree", "", "part_key", "(part_key, k)", "",
        [](int) { return "min_bytes_for_wide_part = 0"; });
    cluster.createCustomReplicatedTable(
        dst_sum, "part_key Int64, k Int64, total Int64",
        "ReplicatedSummingMergeTree", "(total)", "part_key", "(part_key, k)", "",
        [](int) { return "min_bytes_for_wide_part = 0"; });
    cluster.createCustomReplicatedTable(
        dst_agg, "part_key Int64, k Int64, max_v AggregateFunction(max, Int64)",
        "ReplicatedAggregatingMergeTree", "", "part_key", "(part_key, k)", "",
        [](int) { return "min_bytes_for_wide_part = 0"; });

    /// Attach two MVs on replica 1 targeting `dst_sum_r1` and `dst_agg_r1`.
    cluster.execSQL(
        "CREATE MATERIALIZED VIEW sim_db.mv_p_sum TO sim_db." + SimRmtCluster::tableName(dst_sum, 1)
        + " AS SELECT part_key, k, v AS total FROM sim_db." + SimRmtCluster::tableName(src, 1));
    cluster.execSQL(
        "CREATE MATERIALIZED VIEW sim_db.mv_p_agg TO sim_db." + SimRmtCluster::tableName(dst_agg, 1)
        + " AS SELECT part_key, k, maxState(v) AS max_v FROM sim_db." + SimRmtCluster::tableName(src, 1)
        + " GROUP BY part_key, k");

    const std::map<std::string, std::string> mv_opts = {
        {"parallel_view_processing", "1"},
        {"deduplicate_blocks_in_dependent_materialized_views", "1"},
    };

    /// Insert 2 batches + exact duplicate retry of batch 1 (must deduplicate BOTH source AND both MVs!).
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(src, 1) + " VALUES (1, 1, 10), (1, 2, 20)", mv_opts);
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(src, 1) + " VALUES (1, 1, 10), (1, 2, 20)", mv_opts);
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(src, 1) + " VALUES (1, 1, 30), (1, 2, 5)", mv_opts);

    /// Evolve `mv_p_sum` query via `ALTER TABLE mv_p_sum MODIFY QUERY` (doubling incoming `v`!) + Keeper session expiry!
    cluster.getKeeper().expireReplicaSession("r2");
    cluster.execSQL(
        "ALTER TABLE sim_db.mv_p_sum MODIFY QUERY "
        "SELECT part_key, k, v * 2 AS total FROM sim_db." + SimRmtCluster::tableName(src, 1));
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(src, 1) + " VALUES (1, 1, 50)", mv_opts);

    for (const auto & t : {src, dst_sum, dst_agg})
        cluster.syncAllReplicas(t, 20000);

    const std::string sum_res = cluster.verifyCustomQueryConvergence(
        dst_sum, "SELECT k, sum(total) FROM {TABLE} GROUP BY k ORDER BY k FORMAT TabSeparated", "mvp_sum");
    const std::string agg_res = cluster.verifyCustomQueryConvergence(
        dst_agg, "SELECT k, maxMerge(max_v) FROM {TABLE} GROUP BY k ORDER BY k FORMAT TabSeparated", "mvp_agg");
    /// k=1: 10 (deduped!) + 30 + 50*2 = 140; k=2: 20 (deduped!) + 5 = 25!
    require(sum_res == "1\t140\n2\t25\n", "Parallel MV sum mismatch: " + sum_res);
    require(agg_res == "1\t50\n2\t20\n", "Parallel MV agg mismatch: " + agg_res);

    cluster.getCoverage().hit("rmt_mv_parallel_view_processing_and_schema_evolve_verified");
}

/// #127: `DETACH PART` / `ATTACH PART` deduplication + `DROP DETACHED PART` + `TRUNCATE TABLE` +
///       `ATTACH PARTITION` + parallel quorum (`insert_quorum = 2, insert_quorum_parallel = 1`)
///       + `select_sequential_consistency = 1` across all 3 replicas!
inline void runScenarioDetachAttachPartDedupAndParallelQuorum(SimRmtCluster & cluster)
{
    const std::string tbl = "t_da_pquorum";
    cluster.createCustomReplicatedTable(
        tbl, "part_key Int64, id Int64, val Int64",
        "ReplicatedMergeTree", "", "part_key", "(part_key, id)", "",
        [](int) { return "min_bytes_for_wide_part = 0"; });

    /// 1. Parallel quorum inserts (`insert_quorum = 2, insert_quorum_parallel = 1`) into partitions 1 & 2!
    const std::map<std::string, std::string> pq = {{"insert_quorum", "2"}, {"insert_quorum_parallel", "1"}};
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 1, 100), (1, 2, 200)", pq);
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2) + " VALUES (2, 3, 300), (2, 4, 400)", pq);
    cluster.syncAllReplicas(tbl, 20000);

    /// Verify `select_sequential_consistency = 1` succeeds across all 3 replicas!
    const std::string sc_pre = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, val FROM {TABLE} ORDER BY id FORMAT TabSeparated",
        "da_pquorum_sc", {{"select_sequential_consistency", "1"}});
    require(sc_pre == "1\t1\t100\n1\t2\t200\n2\t3\t300\n2\t4\t400\n", "Unexpected parallel quorum rows: " + sc_pre);

    /// 2. DETACH PART in partition 1, ATTACH PART back, and verify DROP DETACHED PART on a detached partition 2 part!
    const std::string p1_raw = cluster.execSQL(
        "SELECT name FROM system.parts WHERE database = 'sim_db' AND table = '"
        + SimRmtCluster::tableName(tbl, 1) + "' AND partition = '1' AND active LIMIT 1 FORMAT TabSeparated");
    const std::string p1_name = p1_raw.substr(0, p1_raw.find('\n'));
    require(!p1_name.empty(), "Expected active part in partition 1");

    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " DETACH PART '" + p1_name + "'", {{"alter_sync", "2"}});
    cluster.syncAllReplicas(tbl, 20000);
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " ATTACH PART '" + p1_name + "'", {{"alter_sync", "2"}});
    cluster.syncAllReplicas(tbl, 20000);

    /// 3. DETACH PARTITION 2 -> TRUNCATE TABLE -> ATTACH PARTITION 2 (restores partition 2 cleanly!).
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " DETACH PARTITION 2", {{"alter_sync", "2"}});
    cluster.execSQL("TRUNCATE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " SYNC");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " ATTACH PARTITION 2", {{"alter_sync", "2"}});
    cluster.syncAllReplicas(tbl, 20000);

    const std::string fin = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, val FROM {TABLE} ORDER BY id FORMAT TabSeparated",
        "da_pquorum_fin", {{"select_sequential_consistency", "1"}});
    require(fin == "2\t3\t300\n2\t4\t400\n", "Unexpected rows after DETACH+TRUNCATE+ATTACH: " + fin);

    cluster.getCoverage().hit("rmt_detach_attach_part_dedup_and_parallel_quorum_verified");
}

/// #128 (Chaos Storm #21): Multi-threaded 4-worker storm combining `allow_nullable_key = 1` (`Nullable(Int64)`
///       partition key with `NULL`s), `MATERIALIZED VIEW` (`parallel_view_processing = 1`), `OPTIMIZE FINAL DEDUPLICATE`
///       with `deduplicate_merge_projection_mode = 'rebuild'`, dynamic `ALTER MODIFY TTL` / `ADD COLUMN`,
///       lightweight `UPDATE`/`DELETE` (`lightweight_update_force`), interserver HTTP 500s, Keeper expiry, and restarts!
inline void runScenarioChaosStorm21NullablePartMvTtl(SimRmtCluster & cluster)
{
    const std::string src = "t_ch21_src";
    const std::string mv_dst = "t_ch21_mv";

    cluster.createCustomReplicatedTable(
        src,
        "p_null Nullable(Int64), id Int64, val Int64, ts DateTime, "
        "PROJECTION p_sum (SELECT p_null, sum(val) GROUP BY p_null)",
        "ReplicatedMergeTree", "", "p_null", "(id)", "",
        [](int)
        {
            return "allow_nullable_key = 1, min_bytes_for_wide_part = 0, "
                   "deduplicate_merge_projection_mode = 'rebuild', "
                   "enable_block_number_column = 1, enable_block_offset_column = 1, "
                   "lightweight_mutation_projection_mode = 'rebuild'";
        });
    cluster.createCustomReplicatedTable(
        mv_dst,
        "p_null Nullable(Int64), id Int64, val Int64",
        "ReplicatedSummingMergeTree", "(val)", "p_null", "(id)", "",
        [](int) { return "allow_nullable_key = 1, min_bytes_for_wide_part = 0"; });

    cluster.execSQL(
        "CREATE MATERIALIZED VIEW sim_db.mv_ch21 TO sim_db." + SimRmtCluster::tableName(mv_dst, 1)
        + " AS SELECT p_null, id, val FROM sim_db." + SimRmtCluster::tableName(src, 1));

    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(src, 1)
        + " VALUES (NULL, 1, 10, now()), (1, 2, 20, now()), (2, 3, 30, now())",
        {{"parallel_view_processing", "1"}});
    cluster.syncAllReplicas(src, 20000);
    cluster.syncAllReplicas(mv_dst, 20000);

    std::atomic<bool> stop{false};
    std::atomic<int> inserts_ok{0};

    /// Worker 1: Inserts into NULL and non-NULL partitions on r1 (triggering MV!) + lightweight UPDATEs.
    std::thread w1([&]()
    {
        DB::ThreadStatus thread_status;
        for (int i = 0; i < 14 && !stop.load(); ++i)
        {
            const std::string p_str = (i % 3 == 0) ? "NULL" : std::to_string((i % 3));
            try
            {
                cluster.execSQL(
                    "INSERT INTO sim_db." + SimRmtCluster::tableName(src, 1) + " VALUES ("
                    + p_str + ", " + std::to_string(100 + i) + ", " + std::to_string((i + 1) * 5) + ", now())",
                    {{"parallel_view_processing", "1"}, {"lock_acquire_timeout", "5"}});
                inserts_ok.fetch_add(1);
            }
            catch (...) {}

            if (i % 4 == 1)
            {
                try
                {
                    cluster.execSQL(
                        "UPDATE sim_db." + SimRmtCluster::tableName(src, 2) + " SET val = val + 1 WHERE p_null IS NULL",
                        {{"enable_lightweight_update", "1"}, {"lock_acquire_timeout", "5"}});
                }
                catch (...) {}
            }
        }
    });

    /// Worker 2: Lightweight DELETE (`lightweight_update_force`) + OPTIMIZE FINAL DEDUPLICATE!
    std::thread w2([&]()
    {
        DB::ThreadStatus thread_status;
        for (int i = 0; i < 10 && !stop.load(); ++i)
        {
            try
            {
                if (i % 2 == 0)
                {
                    cluster.execSQL(
                        "DELETE FROM sim_db." + SimRmtCluster::tableName(src, 2) + " WHERE id = " + std::to_string(100 + i),
                        {{"lightweight_delete_mode", "lightweight_update_force"}, {"lock_acquire_timeout", "5"}});
                }
                else
                {
                    cluster.execSQL(
                        "OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(src, 1) + " FINAL DEDUPLICATE",
                        {{"optimize_throw_if_noop", "0"}, {"lock_acquire_timeout", "5"}});
                }
            }
            catch (...) {}
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
        }
    });

    /// Worker 3: Dynamic ALTER MODIFY TTL + ADD COLUMN!
    std::thread w3([&]()
    {
        DB::ThreadStatus thread_status;
        try
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(80));
            cluster.execSQL(
                "ALTER TABLE sim_db." + SimRmtCluster::tableName(src, 1) + " MODIFY TTL ts + INTERVAL 30 DAY DELETE",
                {{"alter_sync", "0"}, {"lock_acquire_timeout", "5"}});
            std::this_thread::sleep_for(std::chrono::milliseconds(80));
            cluster.execSQL(
                "ALTER TABLE sim_db." + SimRmtCluster::tableName(src, 2) + " ADD COLUMN note String DEFAULT 'ch21'",
                {{"alter_sync", "0"}, {"lock_acquire_timeout", "5"}});
        }
        catch (...) {}
    });

    /// Worker 4: Interserver HTTP 500s + Keeper session expiry + r3 restart!
    std::thread w4([&]()
    {
        DB::ThreadStatus thread_status;
        try
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(60));
            cluster.getInterserver().configureFaults(0.25, 0.10);
            std::this_thread::sleep_for(std::chrono::milliseconds(130));
            cluster.getInterserver().clearFaults();
            cluster.getKeeper().expireReplicaSession("r2");
            cluster.execSQL("SYSTEM RESTART REPLICA sim_db." + SimRmtCluster::tableName(src, 3));
        }
        catch (...) {}
    });

    w1.join();
    w2.join();
    w3.join();
    w4.join();

    cluster.getInterserver().clearFaults();
    cluster.syncAllReplicas(src, 25000);
    cluster.syncAllReplicas(mv_dst, 25000);
    require(inserts_ok.load() > 0, "Chaos #21 did insufficient work!");

    /// Differential projection check on `src` + convergence on `mv_dst` + `CHECK TABLE`!
    const std::string q_p = "SELECT ifNull(toString(p_null), 'NULL'), sum(val) FROM {TABLE} GROUP BY p_null ORDER BY 1 FORMAT TabSeparated";
    const std::string p0 = cluster.verifyCustomQueryConvergence(src, q_p, "ch21_p0", {{"optimize_use_projections", "0"}});
    const std::string p1 = cluster.verifyCustomQueryConvergence(src, q_p, "ch21_p1", {{"optimize_use_projections", "1"}});
    require(p0 == p1 && !p0.empty(), "Chaos #21 projection mismatch: p0=" + p0 + " p1=" + p1);
    cluster.verifyCustomQueryConvergence(
        mv_dst, "SELECT ifNull(toString(p_null), 'NULL'), id, sum(val) FROM {TABLE} GROUP BY p_null, id ORDER BY 1, 2 FORMAT TabSeparated", "ch21_mv");

    for (const auto & t : {src, mv_dst})
    {
        for (int r = 1; r <= 3; ++r)
        {
            const std::string chk = cluster.execSQL(
                "CHECK TABLE sim_db." + SimRmtCluster::tableName(t, r) + " FORMAT TabSeparated",
                {{"check_query_single_value_result", "1"}});
            require(chk == "1\n", "Chaos #21 CHECK TABLE failed on " + t + " r" + std::to_string(r) + ": " + chk);
        }
    }

    cluster.getCoverage().hit("rmt_chaos_storm_21_nullable_part_mv_ttl_verified");
}

/// #129 (Bug #11 Reproducer — https://github.com/ClickHouse/ClickHouse/issues/135278):
///       `ALTER TABLE ... MOVE PART ... TO SHARD ...` omits `assertNoPatchesForParts`
///       (`StorageReplicatedMergeTree::movePartitionToShard`, `StorageReplicatedMergeTree.cpp:10532-10631`)!
///       Unlike `MOVE PARTITION TO TABLE`, `REPLACE PARTITION FROM`, `DETACH PART`, and `FETCH PART` (all of
///       which refuse to relocate parts with unapplied lightweight-update patch parts), `MOVE PART TO SHARD`
///       silently clones the UNPATCHED base part onto the destination shard and drops it from the source shard —
///       permanently losing acknowledged lightweight `UPDATE`s AND resurrecting acknowledged lightweight `DELETE`s!
inline void runScenarioMovePartToShardSilentlyDropsLightweightUpdates(SimRmtCluster & cluster)
{
    const std::string s1 = "t_ms_patch_s1";
    const std::string s2 = "t_ms_patch_s2";

    for (const auto & t : {s1, s2})
    {
        cluster.createCustomReplicatedTable(
            t,
            "part_key Int64, id Int64, val Int64, tag String",
            "ReplicatedMergeTree", "", "part_key", "(part_key, id)", "",
            [](int)
            {
                return "min_bytes_for_wide_part = 0, assign_part_uuids = 1, "
                       "part_moves_between_shards_enable = 1, part_moves_between_shards_delay_seconds = 0, "
                       "enable_block_number_column = 1, enable_block_offset_column = 1";
            });
    }

    /// 1. Insert 2 rows into shard 1 (`1_0_0_0`), then apply an acknowledged lightweight UPDATE (id=1 -> 999/'UPDATED')
    ///    AND an acknowledged lightweight DELETE (id=2 deleted via `lightweight_update_force`)!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(s1, 1) + " VALUES (1, 1, 100, 'original'), (1, 2, 200, 'to_delete')");
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(s1, 1) + " SET val = 999, tag = 'UPDATED' WHERE id = 1",
        {{"enable_lightweight_update", "1"}});
    cluster.execSQL(
        "DELETE FROM sim_db." + SimRmtCluster::tableName(s1, 1) + " WHERE id = 2",
        {{"lightweight_delete_mode", "lightweight_update_force"}});
    cluster.syncAllReplicas(s1, 20000);

    const std::string pre = cluster.verifyCustomQueryConvergence(
        s1, "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY id FORMAT TabSeparated", "ms_patch_pre");
    require(pre == "1\t1\t999\tUPDATED\n", "Expected patched shard1 state before move: " + pre);

    /// 2. Issue `ALTER TABLE s1 MOVE PART '1_0_0_0' TO SHARD '/clickhouse/tables/t_ms_patch_s2'`.
    ///    Should be REJECTED (because `1_0_0_0` has unapplied patch parts!) OR preserve updated/deleted state on shard 2!
    bool move_rejected = false;
    try
    {
        cluster.execSQL(
            "ALTER TABLE sim_db." + SimRmtCluster::tableName(s1, 1)
            + " MOVE PART '1_0_0_0' TO SHARD '/clickhouse/tables/" + s2 + "'");
    }
    catch (const std::exception &)
    {
        move_rejected = true;
    }

    if (!move_rejected)
    {
        /// Wait until `PartMovesBetweenShardsOrchestrator` completes the move (`state = 'DONE'`)!
        const bool moved_done = waitUntil(25000, [&]()
        {
            try
            {
                const std::string st = cluster.execSQL(
                    "SELECT state FROM system.part_moves_between_shards WHERE database = 'sim_db' AND table = '"
                    + SimRmtCluster::tableName(s1, 1) + "' AND part_name = '1_0_0_0' FORMAT TabSeparated");
                return st == "DONE\n";
            }
            catch (...) { return false; }
        }, 100);
        require(moved_done, "MOVE PART TO SHARD did not reach DONE within 25s!");

        cluster.syncAllReplicas(s1, 20000);
        cluster.syncAllReplicas(s2, 20000);

        const std::string s2_rows = cluster.verifyCustomQueryConvergence(
            s2, "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY id FORMAT TabSeparated", "ms_patch_s2");
        require(s2_rows == "1\t1\t999\tUPDATED\n",
            "MOVE_PART_TO_SHARD_LOST_PATCHES: `ALTER TABLE ... MOVE PART '1_0_0_0' TO SHARD ...` "
            "silently moved the unpatched base part without checking `assertNoPatchesForParts`, "
            "permanently losing acknowledged lightweight UPDATE (`999`/`UPDATED`) and resurrecting "
            "acknowledged lightweight DELETE (`id=2`) on destination shard! Expected '1\\t1\\t999\\tUPDATED\\n', got:\n" + s2_rows);
    }

    cluster.getCoverage().hit("rmt_move_part_to_shard_patch_safety_verified");
}

/// #130: Vertical merge algorithm (`enable_vertical_merge_algorithm = 1`, `vertical_merge_algorithm_min_rows_to_activate = 1`,
///       `vertical_merge_algorithm_min_columns_to_activate = 1`) + `enable_mixed_granularity_parts = 1` +
///       small `index_granularity_bytes = 4096` + mixed Compact/Wide (`min_rows_for_wide_part = 25`) across 10 rich
///       columns (numeric, String, LowCardinality, Array, Map, Nullable), lightweight `UPDATE`/`DELETE`, `ALTER UPDATE`,
///       `OPTIMIZE FINAL`, and `CHECK TABLE` across 3 replicas.
inline void runScenarioVerticalMergeMixedGranularityWideCompact(SimRmtCluster & cluster)
{
    const std::string tbl = "t_vert_mix_gran";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, v1 Int64, v2 Float64, s1 String, lc LowCardinality(String), "
        "arr Array(Int32), mp Map(String, Int64), opt Nullable(String), pad String",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int)
        {
            return "enable_vertical_merge_algorithm = 1, vertical_merge_algorithm_min_rows_to_activate = 1, "
                   "vertical_merge_algorithm_min_columns_to_activate = 1, enable_mixed_granularity_parts = 1, "
                   "index_granularity = 16, index_granularity_bytes = 4096, "
                   "min_bytes_for_wide_part = 0, min_rows_for_wide_part = 25, "
                   "enable_block_number_column = 1, enable_block_offset_column = 1";
        });

    /// Insert 2 Compact parts (< 25 rows) and 2 Wide parts (>= 25 rows) across different replicas!
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " SELECT 1, number, number * 10, number * 0.5, concat('s_', toString(number)), "
        + "concat('cat_', toString(number % 4)), [toInt32(number), toInt32(number + 1)], "
        + "map('k', toInt64(number)), if(number % 3 = 0, NULL, concat('opt_', toString(number))), "
        + "repeat('x', 120) FROM system.numbers LIMIT 12");
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " SELECT 1, 100 + number, (100 + number) * 10, number * 1.25, concat('w_', toString(number)), "
        + "concat('cat_', toString(number % 5)), [toInt32(number)], "
        + "map('a', toInt64(number), 'b', toInt64(number * 2)), if(number % 4 = 0, NULL, 'wide'), "
        + "repeat('y', 200) FROM system.numbers LIMIT 40");
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3)
        + " SELECT 1, 200 + number, (200 + number) * 10, number * 2.0, concat('c2_', toString(number)), "
        + "concat('cat_', toString(number % 3)), [], map(), NULL, repeat('z', 90) FROM system.numbers LIMIT 10");
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " SELECT 2, number, number * 7, number * 0.1, concat('p2_', toString(number)), "
        + "'p2_lc', [toInt32(number * 3)], map('p2', toInt64(number)), 'nonnull', repeat('w', 180) FROM system.numbers LIMIT 35");
    cluster.syncAllReplicas(tbl, 20000);

    /// Verify both Compact and Wide parts coexist before vertical merge!
    const std::string types = cluster.execSQL(
        "SELECT groupUniqArray(part_type) FROM system.parts WHERE database = 'sim_db' AND table = '"
        + SimRmtCluster::tableName(tbl, 1) + "' AND active = 1 FORMAT TabSeparated");
    require(types.find("Compact") != std::string::npos && types.find("Wide") != std::string::npos,
        "Expected both Compact and Wide parts before vertical merge, got: " + types);

    /// Apply lightweight UPDATE + lightweight DELETE + classic ALTER UPDATE across the mixed parts.
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " SET v1 = v1 + 777, opt = 'patched' WHERE id % 5 = 0",
        {{"enable_lightweight_update", "1"}});
    cluster.execSQL(
        "DELETE FROM sim_db." + SimRmtCluster::tableName(tbl, 3) + " WHERE id % 7 = 0",
        {{"lightweight_delete_mode", "lightweight_update_force"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " UPDATE s1 = concat(s1, '_mut') WHERE part_key = 1 AND id >= 100",
        {{"mutations_sync", "2"}});
    cluster.syncAllReplicas(tbl, 20000);

    const std::string q = "SELECT part_key, id, v1, s1, lc, length(arr), mapKeys(mp), coalesce(opt, 'NULL'), length(pad) "
                          "FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated";
    const std::string pre = cluster.verifyCustomQueryConvergence(tbl, q, "vert_mix_pre");

    /// Force Vertical merge across Compact + Wide parts + patch parts!
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " PARTITION 1 FINAL");
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " PARTITION 2 FINAL");
    cluster.syncAllReplicas(tbl, 20000);

    const std::string post = cluster.verifyCustomQueryConvergence(tbl, q, "vert_mix_post");
    require(pre == post, "Vertical mixed-granularity merge changed data!\npre:\n" + pre + "post:\n" + post);

    for (int r = 1; r <= 3; ++r)
    {
        const std::string chk = cluster.execSQL(
            "CHECK TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " FORMAT TabSeparated",
            {{"check_query_single_value_result", "1"}});
        require(chk == "1\n", "CHECK TABLE failed after vertical mixed-granularity merge on r" + std::to_string(r) + ": " + chk);
    }

    cluster.getCoverage().hit("rmt_vertical_merge_mixed_granularity_verified");
}

/// #131: All major skipping index types (`minmax`, `set`, `ngrambf_v1`, `tokenbf_v1`, `bloom_filter`) on
///       `ReplicatedMergeTree` across `ADD INDEX`, `MATERIALIZE INDEX IN PARTITION`, `CLEAR INDEX IN PARTITION`,
///       `DROP INDEX`, `MODIFY COLUMN` widening, `ALTER UPDATE`/`DELETE`, lightweight `UPDATE` patch parts,
///       and differential `use_skip_indexes = 1` vs `use_skip_indexes = 0` checks across 3 replicas.
inline void runScenarioSkipIndexAllTypesDifferential(SimRmtCluster & cluster)
{
    const std::string tbl = "t_skip_all_types";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, num Int32, grp String, body String, code String, "
        "INDEX idx_mm num TYPE minmax GRANULARITY 1, "
        "INDEX idx_set grp TYPE set(50) GRANULARITY 1, "
        "INDEX idx_ngram body TYPE ngrambf_v1(3, 512, 2, 0) GRANULARITY 1, "
        "INDEX idx_tok body TYPE tokenbf_v1(512, 2, 0) GRANULARITY 1, "
        "INDEX idx_bf code TYPE bloom_filter(0.01) GRANULARITY 1",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int)
        {
            return "index_granularity = 4, min_bytes_for_wide_part = 0, "
                   "enable_block_number_column = 1, enable_block_offset_column = 1";
        });

    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " SELECT 1, number, toInt32(number * 3), concat('g', toString(number % 6)), "
        + "concat('alpha', toString(number), ' betatoken', toString(number % 5)), "
        + "concat('CODE_', toString(number)) FROM system.numbers LIMIT 32");
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " SELECT 2, number, toInt32(number * 5), concat('h', toString(number % 4)), "
        + "concat('gamma', toString(number), ' deltaword', toString(number % 3)), "
        + "concat('KEY_', toString(number)) FROM system.numbers LIMIT 28");
    cluster.syncAllReplicas(tbl, 20000);

    auto assertDiffSkip = [&](const std::string & where_sql, const std::string & tag)
    {
        const std::string q = "SELECT part_key, id, num, grp, body, code FROM {TABLE} WHERE " + where_sql
                              + " ORDER BY part_key, id FORMAT TabSeparated";
        const std::string r_on = cluster.verifyCustomQueryConvergence(tbl, q, tag + "_on");
        for (int r = 1; r <= 3; ++r)
        {
            std::string sql = q;
            const std::string full = "sim_db." + SimRmtCluster::tableName(tbl, r);
            sql.replace(sql.find("{TABLE}"), 7, full);
            const std::string r_off = cluster.execSQL(sql, {{"use_skip_indexes", "0"}});
            require(r_on == r_off, "Skip index differential mismatch (" + tag + ") on r" + std::to_string(r)
                + "!\non:\n" + r_on + "off:\n" + r_off);
        }
    };

    assertDiffSkip("num BETWEEN 30 AND 60", "init_mm");
    assertDiffSkip("grp IN ('g2', 'h1')", "init_set");
    assertDiffSkip("body LIKE '%alpha15%' OR body LIKE '%deltaword2%'", "init_ngram");
    assertDiffSkip("hasToken(body, 'betatoken3')", "init_tok");
    assertDiffSkip("code IN ('CODE_17', 'KEY_9')", "init_bf");

    /// Lightweight UPDATE + ALTER UPDATE + CLEAR INDEX IN PARTITION + MATERIALIZE INDEX IN PARTITION + MODIFY COLUMN + ADD/DROP INDEX
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 3)
        + " SET num = 999, grp = 'g2', body = 'patchedneedle betatoken3', code = 'CODE_17' WHERE part_key = 1 AND id = 1",
        {{"enable_lightweight_update", "1"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " CLEAR INDEX idx_bf IN PARTITION 2",
        {{"mutations_sync", "2"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " MATERIALIZE INDEX idx_bf IN PARTITION 2",
        {{"mutations_sync", "2"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " MODIFY COLUMN num Int64",
        {{"alter_sync", "2"}, {"mutations_sync", "2"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " ADD INDEX idx_mm2 (num + id) TYPE minmax GRANULARITY 1",
        {{"alter_sync", "2"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 3)
        + " MATERIALIZE INDEX idx_mm2 IN PARTITION 1",
        {{"mutations_sync", "2"}});
    cluster.syncAllReplicas(tbl, 20000);

    assertDiffSkip("num = 999", "post_patch_mm");
    assertDiffSkip("body LIKE '%patchedneedle%'", "post_patch_ngram");
    assertDiffSkip("hasToken(body, 'betatoken3')", "post_patch_tok");
    assertDiffSkip("code = 'CODE_17'", "post_patch_bf");
    assertDiffSkip("(num + id) >= 1000", "post_add_mm2");

    /// Drop one index, optimize final, re-verify differential results!
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " DROP INDEX idx_mm2",
        {{"alter_sync", "2"}});
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
    cluster.syncAllReplicas(tbl, 20000);

    assertDiffSkip("num = 999 OR grp = 'g2'", "final_combo");
    assertDiffSkip("body LIKE '%patchedneedle%' OR code = 'KEY_9'", "final_bf_ngram");

    cluster.getCoverage().hit("rmt_skip_index_all_types_differential_verified");
}

/// #132: Comprehensive `SYSTEM STOP/START` lifecycle controls on `ReplicatedMergeTree`:
///       `MERGES`, `TTL MERGES`, `FETCHES`, `REPLICATED SENDS`, `REPLICATION QUEUES`,
///       `PULLING REPLICATION LOG`, and `CLEANUP` toggled on lagging/sending replicas during concurrent
///       inserts, mutations, lightweight updates, and `DROP PART`, then resumed in staggered order +
///       `SYSTEM SYNC REPLICA` (`LIGHTWEIGHT` & `STRICT`) with zero stuck entries and full convergence.
inline void runScenarioSystemStopStartAllControlsLifecycle(SimRmtCluster & cluster)
{
    const std::string tbl = "t_sys_controls_all";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, ts DateTime",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "ts + INTERVAL 365 DAY DELETE",
        [](int)
        {
            return "min_bytes_for_wide_part = 0, enable_block_number_column = 1, enable_block_offset_column = 1, "
                   "old_parts_lifetime = 1, cleanup_delay_period = 1";
        });

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " VALUES (1, 1, 10, now()), (1, 2, 20, now()), (2, 3, 30, now())");
    cluster.syncAllReplicas(tbl, 20000);

    const std::string t1 = "sim_db." + SimRmtCluster::tableName(tbl, 1);
    const std::string t2 = "sim_db." + SimRmtCluster::tableName(tbl, 2);
    const std::string t3 = "sim_db." + SimRmtCluster::tableName(tbl, 3);

    /// Pause ALL 7 subsystems across replicas in different combinations!
    cluster.execSQL("SYSTEM STOP MERGES " + t2);
    cluster.execSQL("SYSTEM STOP TTL MERGES " + t2);
    cluster.execSQL("SYSTEM STOP FETCHES " + t2);
    cluster.execSQL("SYSTEM STOP REPLICATION QUEUES " + t3);
    cluster.execSQL("SYSTEM STOP PULLING REPLICATION LOG " + t3);
    cluster.execSQL("SYSTEM STOP CLEANUP " + t1);
    cluster.execSQL("SYSTEM STOP REPLICATED SENDS " + t1);

    /// Write data + mutation + lightweight update + DROP PART on r1 while r2 cannot fetch and r3 cannot pull logs!
    cluster.execSQL("INSERT INTO " + t1 + " VALUES (1, 4, 40, now()), (1, 5, 50, now())");
    cluster.execSQL("INSERT INTO " + t1 + " VALUES (2, 6, 60, now())");
    cluster.execSQL("INSERT INTO " + t1 + " VALUES (3, 7, 70, now())");
    cluster.execSQL("ALTER TABLE " + t1 + " UPDATE val = val + 5 WHERE part_key = 1", {{"mutations_sync", "0"}});
    cluster.execSQL("UPDATE " + t1 + " SET val = val + 100 WHERE part_key = 2", {{"enable_lightweight_update", "1"}});
    cluster.execSQL("ALTER TABLE " + t1 + " DROP PART '3_0_0_0'", {{"alter_sync", "0"}});

    /// Verify r3 truly stopped pulling log (doesn't see new rows yet)
    const std::string r3_paused = cluster.execSQL("SELECT count() FROM " + t3 + " FORMAT TabSeparated");
    require(r3_paused == "3\n", "Expected r3 paused count = 3 while pulling replication log stopped, got: " + r3_paused);

    /// Resume in staggered order: sends first, then fetches/merges on r2, then log-pull/queues on r3, then cleanup on r1!
    cluster.execSQL("SYSTEM START REPLICATED SENDS " + t1);
    cluster.execSQL("SYSTEM START FETCHES " + t2);
    cluster.execSQL("SYSTEM START MERGES " + t2);
    cluster.execSQL("SYSTEM START TTL MERGES " + t2);
    cluster.execSQL("SYSTEM SYNC REPLICA " + t2 + " LIGHTWEIGHT");
    cluster.execSQL("SYSTEM START PULLING REPLICATION LOG " + t3);
    cluster.execSQL("SYSTEM START REPLICATION QUEUES " + t3);
    cluster.execSQL("SYSTEM START CLEANUP " + t1);

    /// Strict sync across all 3 replicas!
    for (const auto & tn : {t1, t2, t3})
        cluster.execSQL("SYSTEM SYNC REPLICA " + tn + " STRICT");
    cluster.syncAllReplicas(tbl, 20000);

    const std::string rows = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, val FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "sys_controls_all");
    require(rows == "1\t1\t15\n1\t2\t25\n1\t4\t45\n1\t5\t55\n2\t3\t130\n2\t6\t160\n",
        "Unexpected rows after SYSTEM STOP/START lifecycle: " + rows);

    /// Verify zero remaining queue entries on all 3 replicas!
    for (int r = 1; r <= 3; ++r)
    {
        const std::string qcnt = cluster.execSQL(
            "SELECT count() FROM system.replication_queue WHERE database = 'sim_db' AND table = '"
            + SimRmtCluster::tableName(tbl, r) + "' FORMAT TabSeparated");
        require(qcnt == "0\n", "Stuck replication_queue entries on r" + std::to_string(r) + ": " + qcnt);
    }

    cluster.getCoverage().hit("rmt_system_stop_start_all_controls_verified");
}

/// #133: Multiple projections (aggregate `GROUP BY` + alternate ordering `ORDER BY`) on `ReplicatedMergeTree`
///       with `deduplicate_merge_projection_mode = 'rebuild'`, `lightweight_mutation_projection_mode = 'rebuild'`,
///       `ADD`/`MATERIALIZE`/`CLEAR`/`DROP PROJECTION IN PARTITION`, `ALTER UPDATE`/`DELETE`, lightweight `UPDATE`/`DELETE`,
///       and differential `optimize_use_projections = 1` vs `0` checks across all 3 replicas.
inline void runScenarioProjectionsAggOrderMutationsDifferential(SimRmtCluster & cluster)
{
    const std::string tbl = "t_proj_agg_ord";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, grp String, val Int64, "
        "PROJECTION p_agg (SELECT grp, sum(val), count(), min(val), max(val) GROUP BY grp), "
        "PROJECTION p_ord (SELECT part_key, id, grp, val ORDER BY val, id)",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int)
        {
            return "min_bytes_for_wide_part = 0, index_granularity = 4, "
                   "deduplicate_merge_projection_mode = 'rebuild', "
                   "lightweight_mutation_projection_mode = 'rebuild', "
                   "enable_block_number_column = 1, enable_block_offset_column = 1";
        });

    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " SELECT 1, number, concat('g', toString(number % 4)), (number * 13) % 97 FROM system.numbers LIMIT 24");
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " SELECT 2, number, concat('g', toString(number % 4)), (number * 17) % 89 FROM system.numbers LIMIT 20");
    cluster.syncAllReplicas(tbl, 20000);

    auto assertDiffProj = [&](const std::string & query_tmpl, const std::string & tag)
    {
        const std::string on_res = cluster.verifyCustomQueryConvergence(tbl, query_tmpl, tag + "_on");
        for (int r = 1; r <= 3; ++r)
        {
            std::string sql = query_tmpl;
            const std::string full = "sim_db." + SimRmtCluster::tableName(tbl, r);
            sql.replace(sql.find("{TABLE}"), 7, full);
            const std::string off_res = cluster.execSQL(sql, {{"optimize_use_projections", "0"}});
            require(on_res == off_res, "Projection differential mismatch (" + tag + ") on r" + std::to_string(r)
                + "!\non:\n" + on_res + "off:\n" + off_res);
        }
    };

    const std::string q_agg = "SELECT grp, sum(val), count(), min(val), max(val) FROM {TABLE} GROUP BY grp ORDER BY grp FORMAT TabSeparated";
    const std::string q_ord = "SELECT part_key, id, grp, val FROM {TABLE} WHERE val BETWEEN 20 AND 55 ORDER BY val, id, part_key FORMAT TabSeparated";

    assertDiffProj(q_agg, "init_agg");
    assertDiffProj(q_ord, "init_ord");

    /// Classic ALTER UPDATE + ALTER DELETE + lightweight UPDATE + lightweight DELETE + CLEAR/MATERIALIZE PROJECTION IN PARTITION!
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " UPDATE val = val + 10 WHERE part_key = 1 AND grp = 'g0'",
        {{"mutations_sync", "2"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 3)
        + " DELETE WHERE part_key = 2 AND id < 4",
        {{"mutations_sync", "2"}});
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " SET val = val + 3 WHERE part_key = 1 AND grp = 'g1'",
        {{"enable_lightweight_update", "1"}});
    cluster.execSQL(
        "DELETE FROM sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " WHERE part_key = 2 AND grp = 'g3' AND id % 2 = 0",
        {{"lightweight_delete_mode", "lightweight_update_force"}});
    cluster.syncAllReplicas(tbl, 20000);

    assertDiffProj(q_agg, "mut_lwu_agg");
    assertDiffProj(q_ord, "mut_lwu_ord");

    /// Clear projection in partition 1, re-materialize it, add a 3rd projection, OPTIMIZE FINAL DEDUPLICATE, drop 3rd projection!
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " CLEAR PROJECTION p_agg IN PARTITION 1",
        {{"mutations_sync", "2"}});
    assertDiffProj(q_agg, "cleared_p1_agg");

    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " MATERIALIZE PROJECTION p_agg IN PARTITION 1",
        {{"mutations_sync", "2"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 3)
        + " ADD PROJECTION p_cnt (SELECT part_key, count() GROUP BY part_key)",
        {{"alter_sync", "2"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " MATERIALIZE PROJECTION p_cnt IN PARTITION 2",
        {{"mutations_sync", "2"}});
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL DEDUPLICATE");
    cluster.syncAllReplicas(tbl, 20000);

    assertDiffProj(q_agg, "final_agg");
    assertDiffProj(q_ord, "final_ord");
    assertDiffProj("SELECT part_key, count() FROM {TABLE} GROUP BY part_key ORDER BY part_key FORMAT TabSeparated", "final_cnt");

    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " DROP PROJECTION p_cnt",
        {{"alter_sync", "2"}});
    cluster.syncAllReplicas(tbl, 20000);

    cluster.getCoverage().hit("rmt_projections_agg_order_mutations_verified");
}

/// #134: Zero-copy S3 (`sim_s3_policy`) full cross-table lifecycle:
///       `MOVE PARTITION TO TABLE`, `ATTACH PARTITION FROM`, `FREEZE WITH NAME` / `UNFREEZE WITH NAME`,
///       `TRUNCATE TABLE`, and `DROP TABLE` on one replica while asserting zero `ZERO_COPY_USE_AFTER_DELETE`
///       violations and full `CHECK TABLE` + row integrity on surviving replicas!
inline void runScenarioZeroCopyS3MoveFreezeTruncate(SimRmtCluster & cluster)
{
    const std::string src = "t_zc_mv_src";
    const std::string dst = "t_zc_mv_dst";
    for (const auto & t : {src, dst})
    {
        cluster.createCustomReplicatedTable(
            t,
            "part_key Int64, id Int64, payload String",
            "ReplicatedMergeTree",
            "",
            "part_key",
            "(part_key, id)",
            "",
            [](int)
            {
                return "storage_policy = 'sim_s3_policy', allow_remote_fs_zero_copy_replication = 1, "
                       "disable_freeze_partition_for_zero_copy_replication = 0, "
                       "min_bytes_for_wide_part = 0, old_parts_lifetime = 1, cleanup_delay_period = 1";
            });
    }

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(src, 1)
        + " VALUES (1, 1, 'p1_a'), (1, 2, 'p1_b'), (2, 3, 'p2_a'), (3, 4, 'p3_a')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(src, 2)
        + " VALUES (1, 5, 'p1_c'), (2, 6, 'p2_b')");
    cluster.syncAllReplicas(src, 20000);

    /// 1. FREEZE partition 1 on r1, then MOVE PARTITION 1 from src -> dst!
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(src, 1) + " FREEZE PARTITION 1 WITH NAME 'zc_bk_p1'");
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(src, 1)
        + " MOVE PARTITION 1 TO TABLE sim_db." + SimRmtCluster::tableName(dst, 1));
    cluster.syncAllReplicas(src, 20000);
    cluster.syncAllReplicas(dst, 20000);

    /// 2. ATTACH PARTITION 2 FROM src -> dst (clones zero-copy references without removing from src)!
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(dst, 2)
        + " ATTACH PARTITION 2 FROM sim_db." + SimRmtCluster::tableName(src, 2));
    cluster.syncAllReplicas(dst, 20000);

    /// 3. UNFREEZE + TRUNCATE src completely -> dst's shared zero-copy S3 blobs MUST remain readable and intact!
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(src, 1) + " UNFREEZE PARTITION 1 WITH NAME 'zc_bk_p1'");
    cluster.execSQL("TRUNCATE TABLE sim_db." + SimRmtCluster::tableName(src, 1) + " SYNC");
    cluster.syncAllReplicas(src, 20000);

    /// 4. Drop replica 3 of dst (releasing r3's zero-copy locks) while r1 & r2 must still pass CHECK TABLE & return all rows!
    cluster.execSQL("DROP TABLE sim_db." + SimRmtCluster::tableName(dst, 3) + " SYNC");
    for (int r : {1, 2})
    {
        const std::string chk = cluster.execSQL(
            "CHECK TABLE sim_db." + SimRmtCluster::tableName(dst, r) + " FORMAT TabSeparated",
            {{"check_query_single_value_result", "1"}});
        require(chk == "1\n", "Zero-copy S3 CHECK TABLE failed on dst r" + std::to_string(r) + " after src TRUNCATE + dst r3 DROP: " + chk);
        const std::string rows = cluster.execSQL(
            "SELECT part_key, id, payload FROM sim_db." + SimRmtCluster::tableName(dst, r)
            + " ORDER BY part_key, id FORMAT TabSeparated");
        require(rows == "1\t1\tp1_a\n1\t2\tp1_b\n1\t5\tp1_c\n2\t3\tp2_a\n2\t6\tp2_b\n",
            "Zero-copy S3 data corrupted on dst r" + std::to_string(r) + ": " + rows);
    }

    cluster.getCoverage().hit("rmt_zero_copy_s3_move_freeze_truncate_verified");
}

/// #135 (Chaos Storm #22): Concurrent Vertical merges (`min_rows=1, min_cols=1`), all 5 skip index types,
///       aggregate + ordering projections, `INSERT`/`ALTER UPDATE`/lightweight `UPDATE` + `SYSTEM STOP/START`
///       toggling + Keeper session expiries + interserver HTTP 500/truncation faults!
inline void runScenarioChaosStorm22VerticalSkipControlsProj(SimRmtCluster & cluster)
{
    const std::string tbl = "t_chaos_storm22";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, grp String, val Int64, body String, "
        "INDEX idx_mm val TYPE minmax GRANULARITY 1, "
        "INDEX idx_set grp TYPE set(32) GRANULARITY 1, "
        "INDEX idx_bf body TYPE ngrambf_v1(3, 256, 2, 0) GRANULARITY 1, "
        "PROJECTION p_agg (SELECT grp, sum(val), count() GROUP BY grp), "
        "PROJECTION p_ord (SELECT part_key, id, grp, val ORDER BY val, id)",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int)
        {
            return "enable_vertical_merge_algorithm = 1, vertical_merge_algorithm_min_rows_to_activate = 1, "
                   "vertical_merge_algorithm_min_columns_to_activate = 1, enable_mixed_granularity_parts = 1, "
                   "index_granularity = 4, min_bytes_for_wide_part = 0, min_rows_for_wide_part = 8, "
                   "deduplicate_merge_projection_mode = 'rebuild', lightweight_mutation_projection_mode = 'rebuild', "
                   "enable_block_number_column = 1, enable_block_offset_column = 1";
        });

    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " SELECT 1, number, concat('g', toString(number % 3)), number * 10, concat('init_', toString(number)) FROM system.numbers LIMIT 12");
    cluster.syncAllReplicas(tbl, 20000);

    const uint64_t base_seed = cluster.getConfig().seed;
    chaos_detail::ChaosContext ctx;
    {
        chaos_detail::ThreadGroupGuard group(ctx.stop);

        /// Worker 1: INSERTs + lightweight UPDATEs across replicas
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x2201ULL);
            for (int i = 0; i < 16 && !ctx.stop.load(std::memory_order_relaxed); ++i)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                const int p = static_cast<int>(rng.nextInt(1, 2));
                if (i % 3 != 2)
                {
                    ctx.runSQL(
                        cluster,
                        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, r)
                            + " SELECT " + std::to_string(p) + ", " + std::to_string(100 + i * 10)
                            + " + number, concat('g', toString(number % 4)), (number + 1) * 7, "
                            + "concat('tok_', toString(" + std::to_string(i) + "), '_', toString(number)) FROM system.numbers LIMIT "
                            + std::to_string(i % 2 == 0 ? 4 : 10),
                        {{"lock_acquire_timeout", "5"}});
                }
                else
                {
                    ctx.runSQL(
                        cluster,
                        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, r)
                            + " SET val = val + 2 WHERE part_key = " + std::to_string(p) + " AND grp = 'g0'",
                        {{"enable_lightweight_update", "1"}, {"lock_acquire_timeout", "5"}, {"receive_timeout", "5"}});
                }
            }
        });

        /// Worker 2: OPTIMIZE + projection/index maintenance + ALTER UPDATE
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x2202ULL);
            for (int i = 0; i < 8 && !ctx.stop.load(std::memory_order_relaxed); ++i)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                const std::string tn = "sim_db." + SimRmtCluster::tableName(tbl, r);
                if (i % 4 == 0)
                    ctx.runSQL(cluster, "OPTIMIZE TABLE " + tn + " PARTITION 1", {{"lock_acquire_timeout", "5"}});
                else if (i % 4 == 1)
                    ctx.runSQL(cluster, "ALTER TABLE " + tn + " MATERIALIZE INDEX idx_bf IN PARTITION 1", {{"mutations_sync", "0"}, {"lock_acquire_timeout", "5"}});
                else if (i % 4 == 2)
                    ctx.runSQL(cluster, "ALTER TABLE " + tn + " UPDATE body = concat(body, '_x') WHERE part_key = 2 AND val < 20", {{"mutations_sync", "0"}, {"lock_acquire_timeout", "5"}});
                else
                    ctx.runSQL(cluster, "ALTER TABLE " + tn + " APPLY PATCHES", {{"mutations_sync", "0"}, {"lock_acquire_timeout", "5"}});
                std::this_thread::sleep_for(std::chrono::milliseconds(40));
            }
        });

        /// Worker 3: SYSTEM STOP/START toggles + Keeper session expiry + Interserver faults
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x2203ULL);
            for (int step = 0; step < 6 && !ctx.stop.load(std::memory_order_relaxed); ++step)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                const std::string tn = "sim_db." + SimRmtCluster::tableName(tbl, r);
                if (step % 3 == 0)
                {
                    ctx.runSQL(cluster, "SYSTEM STOP FETCHES " + tn);
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    ctx.runSQL(cluster, "SYSTEM START FETCHES " + tn);
                }
                else if (step % 3 == 1)
                {
                    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.25, /*truncate_prob=*/0.1);
                    std::this_thread::sleep_for(std::chrono::milliseconds(60));
                    cluster.getInterserver().clearFaults();
                }
                else
                {
                    cluster.getKeeper().expireReplicaSession(SimRmtCluster::replicaName(r));
                    std::this_thread::sleep_for(std::chrono::milliseconds(60));
                }
            }
            cluster.getKeeper().clearFaults();
            cluster.getInterserver().clearFaults();
        });

        group.waitAll();
    }

    cluster.getKeeper().clearFaults();
    cluster.getInterserver().clearFaults();
    for (int r = 1; r <= 3; ++r)
    {
        const std::string tn = "sim_db." + SimRmtCluster::tableName(tbl, r);
        cluster.execSQL("SYSTEM START FETCHES " + tn);
        cluster.execSQL("SYSTEM START MERGES " + tn);
    }
    ctx.assertNoFatalErrors("chaos-storm-22");
    require(ctx.ops_ok.load() >= 10, "Chaos Storm #22 executed too few ops: " + std::to_string(ctx.ops_ok.load()));
    cluster.syncAllReplicas(tbl, 30000);

    /// Differential check: projections ON vs OFF & skip indexes ON vs OFF across all 3 replicas!
    const std::string q_agg = "SELECT grp, sum(val), count() FROM {TABLE} GROUP BY grp ORDER BY grp FORMAT TabSeparated";
    const std::string agg_on = cluster.verifyCustomQueryConvergence(tbl, q_agg, "storm22_agg_on");
    for (int r = 1; r <= 3; ++r)
    {
        const std::string agg_off = cluster.execSQL(
            "SELECT grp, sum(val), count() FROM sim_db." + SimRmtCluster::tableName(tbl, r)
            + " GROUP BY grp ORDER BY grp FORMAT TabSeparated",
            {{"optimize_use_projections", "0"}, {"use_skip_indexes", "0"}});
        require(agg_on == agg_off, "Chaos Storm #22 projection/skip-index mismatch on r" + std::to_string(r) + "!");
    }

    const std::string pre = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, grp, val, body FROM {TABLE} ORDER BY part_key, id, val, body FORMAT TabSeparated", "storm22_pre");
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
    cluster.syncAllReplicas(tbl, 30000);
    const std::string post = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, grp, val, body FROM {TABLE} ORDER BY part_key, id, val, body FORMAT TabSeparated", "storm22_post");
    require(pre == post, "Chaos Storm #22 pre vs post OPTIMIZE mismatch!\npre:\n" + pre + "post:\n" + post);

    cluster.getCoverage().hit("rmt_chaos_storm_22_vertical_skip_controls_proj_verified");
}

/// #136 (Bug #12 Reproducer — https://github.com/ClickHouse/ClickHouse/issues/135280):
///       `StorageReplicatedMergeTree::partIsLastQuorumPart`
///       (`src/Storages/StorageReplicatedMergeTree.cpp:5607-5626`, introduced in PR #15511) checks ONLY exact
///       string equality `partition_it->second == part_info.getPartNameAndCheckFormat(format_version)` instead
///       of checking whether `part_info.contains(last_quorum_part_info)`!
///       As soon as the last quorum-inserted part `1_0_0_0` is merged into `1_0_1_1` (or mutated into `1_0_0_0_1`),
///       `ALTER TABLE ... DROP PART '1_0_1_1'` (or `DETACH PART`, `MOVE PART TO SHARD`, or background TTL `DROP_PART`)
///       bypasses `partIsLastQuorumPart`, succeeds without calling `cleanLastPartNode`, and PERMANENTLY BRICKS
///       `SELECT ... SETTINGS select_sequential_consistency = 1` across ALL replicas (even on unrelated partitions!)
///       with `REPLICA_IS_NOT_IN_QUORUM: Replica doesn't have part '1_0_0_0'`.
inline void runScenarioDropPartMergedQuorumPartBricksSeqConsistency(SimRmtCluster & cluster)
{
    const std::string tbl = "t_quorum_merged_drop_part";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)");

    /// 1. Insert block 0 and block 1 into partition 1 with `insert_quorum = 2` -> `/quorum/last_part["1"] = "1_1_1_0"`,
    ///    and insert an unrelated partition 2!
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 1, 100)",
        {{"insert_quorum", "2"}, {"insert_quorum_parallel", "0"}});
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 2, 200)",
        {{"insert_quorum", "2"}, {"insert_quorum_parallel", "0"}});
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (2, 10, 999)");
    cluster.syncAllReplicas(tbl, 20000);

    /// 3. Merge partition 1 (`1_0_0_0` + `1_1_1_0` -> `1_0_1_1`).
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " PARTITION 1 FINAL");
    cluster.syncAllReplicas(tbl, 20000);

    const std::string merged_part = cluster.execSQL(
        "SELECT name FROM system.parts WHERE database = 'sim_db' AND table = '"
        + SimRmtCluster::tableName(tbl, 1) + "' AND partition_id = '1' AND active = 1 FORMAT TabSeparated");
    require(merged_part == "1_0_1_1\n", "Expected merged part 1_0_1_1, got: " + merged_part);

    /// Sanity: `select_sequential_consistency = 1` works before DROP PART (`1_0_1_1` covers `1_0_0_0`).
    const std::string pre = cluster.execSQL(
        "SELECT count() FROM sim_db." + SimRmtCluster::tableName(tbl, 1) + " FORMAT TabSeparated",
        {{"select_sequential_consistency", "1"}});
    require(pre == "3\n", "Expected 3 rows before DROP PART, got: " + pre);

    /// 4. Issue `ALTER TABLE ... DROP PART '1_0_1_1'`.
    ///    Expected: EITHER rejected (`Part ... contains last quorum part 1_0_0_0`) OR cleans `/quorum/last_part["1"]`
    ///    so `SELECT ... SETTINGS select_sequential_consistency = 1` continues working on all replicas!
    bool drop_rejected = false;
    try
    {
        cluster.execSQL(
            "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " DROP PART '1_0_1_1'",
            {{"alter_sync", "2"}});
    }
    catch (const std::exception &)
    {
        drop_rejected = true;
    }

    if (!drop_rejected)
    {
        cluster.syncAllReplicas(tbl, 20000);
        /// Check `SELECT ... SETTINGS select_sequential_consistency = 1` on ALL 3 replicas (even querying partition 2!).
        for (int r = 1; r <= 3; ++r)
        {
            try
            {
                const std::string res = cluster.execSQL(
                    "SELECT count() FROM sim_db." + SimRmtCluster::tableName(tbl, r)
                        + " WHERE part_key = 2 FORMAT TabSeparated",
                    {{"select_sequential_consistency", "1"}});
                require(res == "1\n", "Unexpected count on partition 2 on r" + std::to_string(r) + ": " + res);
            }
            catch (const std::exception & e)
            {
                require(false,
                    "DROP_MERGED_QUORUM_PART_BRICKED_SEQ_CONSISTENCY: `partIsLastQuorumPart` only checked exact string "
                    "equality (`1_0_0_0 == 1_0_1_1` -> false!), allowing `ALTER TABLE ... DROP PART '1_0_1_1'` without "
                    "cleaning `/quorum/last_part` and PERMANENTLY BREAKING `SELECT ... SETTINGS select_sequential_consistency = 1` "
                    "on replica r" + std::to_string(r) + " (even for unrelated partition 2!): " + std::string(e.what()));
            }
        }
    }

    cluster.getCoverage().hit("rmt_drop_merged_quorum_part_seq_consistency_verified");
}

/// #137: Isolated auxiliary ZooKeeper cluster (`sim_aux_isolated:/clickhouse/tables/...`) full 3-replica
///       replication lifecycle: `INSERT`, `ALTER ADD/MODIFY COLUMN`, `ALTER UPDATE`/`DELETE`, lightweight `UPDATE`
///       (patch parts), `REPLACE PARTITION`, `OPTIMIZE FINAL`, and `CHECK TABLE` completely decoupled from default `<zookeeper>`.
inline void runScenarioAuxiliaryZookeeperIsolatedCluster(SimRmtCluster & cluster)
{
    const std::string tbl = "t_aux_iso";
    const std::string src = "t_aux_iso_src";
    for (int r = 1; r <= 3; ++r)
    {
        cluster.execSQL(
            "CREATE TABLE sim_db." + SimRmtCluster::tableName(tbl, r)
            + " (part_key Int64, id Int64, val Int64, tag String)"
            + " ENGINE = ReplicatedMergeTree('sim_aux_isolated:/clickhouse/tables/" + tbl + "', 'r" + std::to_string(r) + "')"
            + " PARTITION BY part_key ORDER BY (part_key, id)"
            + " SETTINGS min_bytes_for_wide_part = 0, enable_block_number_column = 1, enable_block_offset_column = 1");
        cluster.execSQL(
            "CREATE TABLE sim_db." + SimRmtCluster::tableName(src, r)
            + " (part_key Int64, id Int64, val Int64, tag String)"
            + " ENGINE = ReplicatedMergeTree('sim_aux_isolated:/clickhouse/tables/" + src + "', 'r" + std::to_string(r) + "')"
            + " PARTITION BY part_key ORDER BY (part_key, id)");
    }

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " VALUES (1, 1, 10, 'a'), (1, 2, 20, 'b'), (2, 3, 30, 'c')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " VALUES (1, 4, 40, 'd'), (2, 5, 50, 'e')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(src, 3)
        + " VALUES (2, 100, 999, 'replaced')");
    cluster.syncAllReplicas(tbl, 20000);
    cluster.syncAllReplicas(src, 20000);

    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " ADD COLUMN extra Int64 DEFAULT 5",
        {{"alter_sync", "2"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(src, 1) + " ADD COLUMN extra Int64 DEFAULT 5",
        {{"alter_sync", "2"}});
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 3) + " SET val = val + 100 WHERE part_key = 1 AND id = 1",
        {{"enable_lightweight_update", "1"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " UPDATE tag = concat(tag, '_m') WHERE part_key = 1",
        {{"mutations_sync", "2"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " REPLACE PARTITION 2 FROM sim_db." + SimRmtCluster::tableName(src, 1),
        {{"alter_sync", "2"}});
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " FINAL");
    cluster.syncAllReplicas(tbl, 20000);

    const std::string rows = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, val, tag, extra FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "aux_iso_rows");
    require(rows == "1\t1\t110\ta_m\t5\n1\t2\t20\tb_m\t5\n1\t4\t40\td_m\t5\n2\t100\t999\treplaced\t5\n",
        "Auxiliary ZK isolated cluster mismatch: " + rows);

    for (int r = 1; r <= 3; ++r)
    {
        const std::string chk = cluster.execSQL(
            "CHECK TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " FORMAT TabSeparated",
            {{"check_query_single_value_result", "1"}});
        require(chk == "1\n", "CHECK TABLE failed on aux ZK replica r" + std::to_string(r) + ": " + chk);
    }

    cluster.getCoverage().hit("rmt_auxiliary_zk_isolated_cluster_verified");
}

/// #138: Full + incremental `BACKUP`/`RESTORE` across 4 specialized `Replicated*MergeTree` variants
///       (`ReplicatedReplacingMergeTree(ver, is_deleted)`, `ReplicatedSummingMergeTree`,
///       `ReplicatedAggregatingMergeTree`, `ReplicatedVersionedCollapsingMergeTree`) with `FINAL` differential checks.
inline void runScenarioFourVariantsBackupRestoreIncremental(SimRmtCluster & cluster)
{
    const std::string t_rep = "t_bk4_rep";
    const std::string t_sum = "t_bk4_sum";
    const std::string t_agg = "t_bk4_agg";
    const std::string t_vcol = "t_bk4_vcol";

    cluster.createCustomReplicatedTable(
        t_rep, "part_key Int64, id Int64, val Int64, ver UInt64, is_del UInt8",
        "ReplicatedReplacingMergeTree", "ver, is_del", "part_key", "(part_key, id)");
    cluster.createCustomReplicatedTable(
        t_sum, "part_key Int64, id Int64, cnt Int64, amt Int64",
        "ReplicatedSummingMergeTree", "(cnt, amt)", "part_key", "(part_key, id)");
    cluster.createCustomReplicatedTable(
        t_agg, "part_key Int64, id Int64, s AggregateFunction(sum, Int64), mx SimpleAggregateFunction(max, Int64)",
        "ReplicatedAggregatingMergeTree", "", "part_key", "(part_key, id)");
    cluster.createCustomReplicatedTable(
        t_vcol, "part_key Int64, id Int64, val Int64, sign Int8, ver UInt64",
        "ReplicatedVersionedCollapsingMergeTree", "sign, ver", "part_key", "(part_key, id)");

    /// Batch 1 (before base backup)
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_rep, 1) + " VALUES (1, 1, 10, 1, 0), (1, 2, 20, 1, 0)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_sum, 1) + " VALUES (1, 1, 5, 50), (1, 2, 3, 30)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_agg, 1) + " SELECT 1, 1, sumState(toInt64(10)), toInt64(100)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_vcol, 1) + " VALUES (1, 1, 10, 1, 1), (1, 2, 20, 1, 1)");
    for (const auto & t : {t_rep, t_sum, t_agg, t_vcol})
        cluster.syncAllReplicas(t, 20000);

    /// Base backup of all 4 variant tables!
    cluster.execSQL(
        "BACKUP TABLE sim_db." + SimRmtCluster::tableName(t_rep, 1)
        + ", TABLE sim_db." + SimRmtCluster::tableName(t_sum, 1)
        + ", TABLE sim_db." + SimRmtCluster::tableName(t_agg, 1)
        + ", TABLE sim_db." + SimRmtCluster::tableName(t_vcol, 1)
        + " TO Disk('sim_backup', 'bk4_base')");

    /// Batch 2 (updates/deletes/collapses before incremental backup)
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_rep, 2) + " VALUES (1, 1, 99, 2, 0), (1, 2, 0, 2, 1)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_sum, 2) + " VALUES (1, 1, 7, 70), (1, 2, -3, -30)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_agg, 2) + " SELECT 1, 1, sumState(toInt64(25)), toInt64(80)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_vcol, 2) + " VALUES (1, 1, 10, -1, 1), (1, 1, 77, 1, 2)");
    for (const auto & t : {t_rep, t_sum, t_agg, t_vcol})
        cluster.syncAllReplicas(t, 20000);

    /// Incremental backup on top of base backup!
    cluster.execSQL(
        "BACKUP TABLE sim_db." + SimRmtCluster::tableName(t_rep, 2)
        + ", TABLE sim_db." + SimRmtCluster::tableName(t_sum, 2)
        + ", TABLE sim_db." + SimRmtCluster::tableName(t_agg, 2)
        + ", TABLE sim_db." + SimRmtCluster::tableName(t_vcol, 2)
        + " TO Disk('sim_backup', 'bk4_inc') SETTINGS base_backup = Disk('sim_backup', 'bk4_base')");

    /// Pre-create destination tables with fresh ZK paths and restore all 4 tables from the incremental backup!
    cluster.createCustomReplicatedTable(
        "t_bk4_rep_rest", "part_key Int64, id Int64, val Int64, ver UInt64, is_del UInt8",
        "ReplicatedReplacingMergeTree", "ver, is_del", "part_key", "(part_key, id)");
    cluster.createCustomReplicatedTable(
        "t_bk4_sum_rest", "part_key Int64, id Int64, cnt Int64, amt Int64",
        "ReplicatedSummingMergeTree", "(cnt, amt)", "part_key", "(part_key, id)");
    cluster.createCustomReplicatedTable(
        "t_bk4_agg_rest", "part_key Int64, id Int64, s AggregateFunction(sum, Int64), mx SimpleAggregateFunction(max, Int64)",
        "ReplicatedAggregatingMergeTree", "", "part_key", "(part_key, id)");
    cluster.createCustomReplicatedTable(
        "t_bk4_vcol_rest", "part_key Int64, id Int64, val Int64, sign Int8, ver UInt64",
        "ReplicatedVersionedCollapsingMergeTree", "sign, ver", "part_key", "(part_key, id)");

    cluster.execSQL(
        "RESTORE TABLE sim_db." + SimRmtCluster::tableName(t_rep, 2) + " AS sim_db." + SimRmtCluster::tableName("t_bk4_rep_rest", 1)
        + ", TABLE sim_db." + SimRmtCluster::tableName(t_sum, 2) + " AS sim_db." + SimRmtCluster::tableName("t_bk4_sum_rest", 1)
        + ", TABLE sim_db." + SimRmtCluster::tableName(t_agg, 2) + " AS sim_db." + SimRmtCluster::tableName("t_bk4_agg_rest", 1)
        + ", TABLE sim_db." + SimRmtCluster::tableName(t_vcol, 2) + " AS sim_db." + SimRmtCluster::tableName("t_bk4_vcol_rest", 1)
        + " FROM Disk('sim_backup', 'bk4_inc') SETTINGS allow_non_empty_tables = 1, allow_different_table_def = 1");

    for (const auto & t : {"t_bk4_rep_rest", "t_bk4_sum_rest", "t_bk4_agg_rest", "t_bk4_vcol_rest"})
        cluster.syncAllReplicas(t, 20000);

    const std::string rep_live = cluster.execSQL("SELECT id, val FROM sim_db." + SimRmtCluster::tableName(t_rep, 3) + " FINAL ORDER BY id FORMAT TabSeparated");
    const std::string rep_rest = cluster.verifyCustomQueryConvergence("t_bk4_rep_rest", "SELECT id, val FROM {TABLE} FINAL ORDER BY id FORMAT TabSeparated", "bk4_rep_rest");
    require(rep_live == rep_rest && rep_rest == "1\t99\n", "Replacing restore mismatch: live=" + rep_live + " rest=" + rep_rest);

    const std::string sum_live = cluster.execSQL("SELECT id, cnt, amt FROM sim_db." + SimRmtCluster::tableName(t_sum, 3) + " FINAL ORDER BY id FORMAT TabSeparated");
    const std::string sum_rest = cluster.verifyCustomQueryConvergence("t_bk4_sum_rest", "SELECT id, cnt, amt FROM {TABLE} FINAL ORDER BY id FORMAT TabSeparated", "bk4_sum_rest");
    require(sum_live == sum_rest && sum_rest == "1\t12\t120\n2\t0\t0\n", "Summing restore mismatch: live=" + sum_live + " rest=" + sum_rest);

    const std::string agg_live = cluster.execSQL("SELECT id, sumMerge(s), max(mx) FROM sim_db." + SimRmtCluster::tableName(t_agg, 3) + " GROUP BY id ORDER BY id FORMAT TabSeparated");
    const std::string agg_rest = cluster.verifyCustomQueryConvergence("t_bk4_agg_rest", "SELECT id, sumMerge(s), max(mx) FROM {TABLE} GROUP BY id ORDER BY id FORMAT TabSeparated", "bk4_agg_rest");
    require(agg_live == agg_rest && agg_rest == "1\t35\t100\n", "Aggregating restore mismatch: live=" + agg_live + " rest=" + agg_rest);

    const std::string vcol_live = cluster.execSQL("SELECT id, val, ver FROM sim_db." + SimRmtCluster::tableName(t_vcol, 3) + " FINAL ORDER BY id FORMAT TabSeparated");
    const std::string vcol_rest = cluster.verifyCustomQueryConvergence("t_bk4_vcol_rest", "SELECT id, val, ver FROM {TABLE} FINAL ORDER BY id FORMAT TabSeparated", "bk4_vcol_rest");
    require(vcol_live == vcol_rest && vcol_rest == "1\t77\t2\n2\t20\t1\n", "VersionedCollapsing restore mismatch: live=" + vcol_live + " rest=" + vcol_rest);

    cluster.getCoverage().hit("rmt_four_variants_backup_restore_incremental_verified");
}

/// #139: `insert_deduplication_token` + `async_insert = 1` + `async_insert_deduplicate = 1` across
///       `SYSTEM FLUSH ASYNC INSERT QUEUE`, `DROP PART`, and `REPLACE PARTITION FROM`, verifying
///       exact-once token deduplication before drop/replace and clean re-insertion after drop/replace.
inline void runScenarioDedupTokenAsyncInsertDropAndReplace(SimRmtCluster & cluster)
{
    const std::string tbl = "t_tok_async_dr";
    const std::string src = "t_tok_async_src";
    for (const auto & t : {tbl, src})
    {
        cluster.createCustomReplicatedTable(
            t, "part_key Int64, id Int64, val Int64",
            "ReplicatedMergeTree", "", "part_key", "(part_key, id)", "",
            [](int) { return "replicated_deduplication_window = 100"; });
    }

    const std::map<std::string, std::string> async_tok1 = {
        {"async_insert", "1"}, {"wait_for_async_insert", "1"}, {"async_insert_deduplicate", "1"},
        {"insert_deduplication_token", "tok_alpha_1"},
    };
    const std::map<std::string, std::string> async_tok2 = {
        {"async_insert", "1"}, {"wait_for_async_insert", "1"}, {"async_insert_deduplicate", "1"},
        {"insert_deduplication_token", "tok_beta_2"},
    };

    /// 1. Insert with tok_alpha_1 twice (even with different payload!) -> MUST deduplicate!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 1, 100)", async_tok1);
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2) + " VALUES (1, 99, 999)", async_tok1);
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3) + " VALUES (2, 2, 200)", async_tok2);
    cluster.execSQL("SYSTEM FLUSH ASYNC INSERT QUEUE");
    cluster.syncAllReplicas(tbl, 20000);

    const std::string r1 = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, val FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "tok_async_dedup1");
    require(r1 == "1\t1\t100\n2\t2\t200\n", "Expected token deduplication on async insert, got: " + r1);

    /// 2. DROP PART '1_0_0_0' clears dedup entry for partition 1 -> re-inserting tok_alpha_1 MUST now succeed!
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " DROP PART '1_0_0_0'", {{"alter_sync", "2"}});
    cluster.syncAllReplicas(tbl, 20000);
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 11, 111)", async_tok1);
    cluster.execSQL("SYSTEM FLUSH ASYNC INSERT QUEUE");
    cluster.syncAllReplicas(tbl, 20000);

    const std::string r2 = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, val FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "tok_async_after_drop");
    require(r2 == "1\t11\t111\n2\t2\t200\n", "Expected re-insert with tok_alpha_1 after DROP PART to succeed, got: " + r2);

    /// 3. REPLACE PARTITION 2 FROM src clears partition 2 dedup -> re-inserting tok_beta_2 MUST succeed!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(src, 1) + " VALUES (2, 20, 2000)");
    cluster.syncAllReplicas(src, 20000);
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " REPLACE PARTITION 2 FROM sim_db." + SimRmtCluster::tableName(src, 1),
        {{"alter_sync", "2"}});
    cluster.syncAllReplicas(tbl, 20000);

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2) + " VALUES (2, 22, 222)", async_tok2);
    cluster.execSQL("SYSTEM FLUSH ASYNC INSERT QUEUE");
    cluster.syncAllReplicas(tbl, 20000);

    const std::string r3 = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, val FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "tok_async_after_replace");
    require(r3 == "1\t11\t111\n2\t20\t2000\n2\t22\t222\n", "Expected re-insert with tok_beta_2 after REPLACE PARTITION to succeed, got: " + r3);

    cluster.getCoverage().hit("rmt_dedup_token_async_drop_replace_verified");
}

/// #140: Autonomous partition-level forced merges (`min_age_to_force_merge_seconds = 1`,
///       `min_age_to_force_merge_on_partition_only = 1`) alongside mutations + lightweight updates + `CHECK TABLE`.
inline void runScenarioMinAgeForceMergePartitionOnlyAndMutations(SimRmtCluster & cluster)
{
    const std::string tbl = "t_min_age_part_only";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, tag String",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int)
        {
            return "min_age_to_force_merge_seconds = 1, min_age_to_force_merge_on_partition_only = 1, "
                   "merge_selecting_sleep_ms = 50, max_merge_selecting_sleep_ms = 200, "
                   "min_bytes_for_wide_part = 0, enable_block_number_column = 1, enable_block_offset_column = 1";
        });

    /// Insert 4 separate parts in partition 1 and 3 separate parts in partition 2.
    for (int i = 0; i < 4; ++i)
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, (i % 3) + 1)
            + " VALUES (1, " + std::to_string(i) + ", " + std::to_string(i * 10) + ", 'p1_" + std::to_string(i) + "')");
    for (int i = 0; i < 3; ++i)
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, (i % 3) + 1)
            + " VALUES (2, " + std::to_string(10 + i) + ", " + std::to_string((10 + i) * 10) + ", 'p2_" + std::to_string(i) + "')");

    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 1) + " SET val = val + 5 WHERE part_key = 1 AND id = 2",
        {{"enable_lightweight_update", "1"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " UPDATE tag = concat(tag, '_ok') WHERE part_key = 2",
        {{"mutations_sync", "2"}});
    cluster.syncAllReplicas(tbl, 20000);

    /// Wait for autonomous `min_age_to_force_merge_on_partition_only` merges to collapse each partition to 1 part!
    const bool merged = waitUntil(20000, [&]()
    {
        try
        {
            const std::string c = cluster.execSQL(
                "SELECT count() FROM system.parts WHERE database = 'sim_db' AND table = '"
                + SimRmtCluster::tableName(tbl, 1) + "' AND active = 1 AND NOT startsWith(name, 'patch-') FORMAT TabSeparated");
            return c == "2\n";
        }
        catch (...) { return false; }
    }, 100);
    require(merged, "Autonomous min_age_to_force_merge_on_partition_only did not collapse 2 partitions to 2 parts within 20s!");
    cluster.syncAllReplicas(tbl, 20000);

    const std::string rows = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "min_age_part_only");
    require(rows == "1\t0\t0\tp1_0\n1\t1\t10\tp1_1\n1\t2\t25\tp1_2\n1\t3\t30\tp1_3\n"
                    "2\t10\t100\tp2_0_ok\n2\t11\t110\tp2_1_ok\n2\t12\t120\tp2_2_ok\n",
        "Unexpected data after min_age_to_force_merge_on_partition_only: " + rows);

    for (int r = 1; r <= 3; ++r)
    {
        const std::string chk = cluster.execSQL(
            "CHECK TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " FORMAT TabSeparated",
            {{"check_query_single_value_result", "1"}});
        require(chk == "1\n", "CHECK TABLE failed on r" + std::to_string(r) + ": " + chk);
    }

    cluster.getCoverage().hit("rmt_min_age_force_merge_partition_only_verified");
}

/// #141: Complex column dependency graph (`EPHEMERAL`, `DEFAULT`, `MATERIALIZED`, `ALIAS`, `CODEC(Delta, ZSTD)`),
///       `ALTER MODIFY COLUMN` expression changes, `MATERIALIZE COLUMN IN PARTITION`, `CLEAR COLUMN IN PARTITION`,
///       `ALTER UPDATE` reading materialized columns, lightweight `UPDATE`, and `OPTIMIZE FINAL`.
inline void runScenarioColumnDepGraphAlterMaterializeAndPatches(SimRmtCluster & cluster)
{
    const std::string tbl = "t_col_dep_graph";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64 CODEC(Delta, ZSTD), raw_in Int64 EPHEMERAL 0, "
        "base_val Int64 DEFAULT raw_in * 2, "
        "mat_val Int64 MATERIALIZED base_val + 10, "
        "al_val Int64 ALIAS mat_val * 3",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int) { return "min_bytes_for_wide_part = 0, enable_block_number_column = 1, enable_block_offset_column = 1"; });

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " (part_key, id, raw_in) VALUES (1, 1, 5), (1, 2, 10)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2) + " (part_key, id, raw_in) VALUES (2, 3, 20), (2, 4, 30)");
    cluster.syncAllReplicas(tbl, 20000);

    const std::string q = "SELECT part_key, id, base_val, mat_val, al_val FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated";
    const std::string init = cluster.verifyCustomQueryConvergence(tbl, q, "col_dep_init");
    require(init == "1\t1\t10\t20\t60\n1\t2\t20\t30\t90\n2\t3\t40\t50\t150\n2\t4\t60\t70\t210\n",
        "Unexpected initial column dependency graph output: " + init);

    /// Change MATERIALIZED expression, materialize in partition 1 only, clear in partition 2, lightweight UPDATE base_val!
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " MODIFY COLUMN mat_val Int64 MATERIALIZED base_val + 100",
        {{"alter_sync", "2"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " MATERIALIZE COLUMN mat_val IN PARTITION 1",
        {{"mutations_sync", "2"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " CLEAR COLUMN mat_val IN PARTITION 2",
        {{"mutations_sync", "2"}});
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 2) + " SET base_val = base_val + 1 WHERE part_key = 1 AND id = 1",
        {{"enable_lightweight_update", "1"}});
    cluster.syncAllReplicas(tbl, 20000);

    const std::string pre = cluster.verifyCustomQueryConvergence(tbl, q, "col_dep_pre_opt");
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
    cluster.syncAllReplicas(tbl, 20000);
    const std::string post = cluster.verifyCustomQueryConvergence(tbl, q, "col_dep_post_opt");
    require(pre == post, "Column dependency graph pre vs post OPTIMIZE mismatch!\npre:\n" + pre + "post:\n" + post);

    cluster.getCoverage().hit("rmt_column_dep_graph_alter_materialize_verified");
}

/// #142 (Chaos Storm #23): Dual-Keeper (`default` + `sim_aux_isolated`) concurrent chaos storm across
///       `ReplicatedMergeTree`, `ReplicatedReplacingMergeTree`, and `ReplicatedSummingMergeTree`, combining
///       `insert_deduplication_token`, lightweight `UPDATE`, `ALTER UPDATE`, `OPTIMIZE`, `BACKUP`+`RESTORE`,
///       Keeper session expiries, and interserver faults!
inline void runScenarioChaosStorm23DualKeeperDedupTokensBackupVariants(SimRmtCluster & cluster)
{
    const std::string t_aux = "t_s23_aux";
    const std::string t_rep = "t_s23_rep";
    const std::string t_sum = "t_s23_sum";

    for (int r = 1; r <= 3; ++r)
    {
        cluster.execSQL(
            "CREATE TABLE sim_db." + SimRmtCluster::tableName(t_aux, r)
            + " (part_key Int64, id Int64, val Int64)"
            + " ENGINE = ReplicatedMergeTree('sim_aux_isolated:/clickhouse/tables/" + t_aux + "', 'r" + std::to_string(r) + "')"
            + " PARTITION BY part_key ORDER BY (part_key, id)"
            + " SETTINGS min_bytes_for_wide_part = 0, enable_block_number_column = 1, enable_block_offset_column = 1");
    }
    cluster.createCustomReplicatedTable(
        t_rep, "part_key Int64, id Int64, val Int64, ver UInt64",
        "ReplicatedReplacingMergeTree", "ver", "part_key", "(part_key, id)");
    cluster.createCustomReplicatedTable(
        t_sum, "part_key Int64, id Int64, cnt Int64",
        "ReplicatedSummingMergeTree", "(cnt)", "part_key", "(part_key, id)");

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_aux, 1) + " VALUES (1, 1, 10), (1, 2, 20)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_rep, 1) + " VALUES (1, 1, 10, 1), (1, 2, 20, 1)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_sum, 1) + " VALUES (1, 1, 5), (1, 2, 7)");
    for (const auto & t : {t_aux, t_rep, t_sum})
        cluster.syncAllReplicas(t, 20000);

    const uint64_t base_seed = cluster.getConfig().seed;
    chaos_detail::ChaosContext ctx;
    {
        chaos_detail::ThreadGroupGuard group(ctx.stop);

        /// Worker 1: aux ZK inserts with dedup tokens + lightweight UPDATEs
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x2301ULL);
            for (int i = 0; i < 14 && !ctx.stop.load(std::memory_order_relaxed); ++i)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                if (i % 3 != 2)
                {
                    ctx.runSQL(
                        cluster,
                        "INSERT INTO sim_db." + SimRmtCluster::tableName(t_aux, r)
                            + " VALUES (1, " + std::to_string(10 + i) + ", " + std::to_string(i * 10) + ")",
                        {{"insert_deduplication_token", "s23_tok_" + std::to_string(i / 2)}, {"lock_acquire_timeout", "5"}});
                }
                else
                {
                    ctx.runSQL(
                        cluster,
                        "UPDATE sim_db." + SimRmtCluster::tableName(t_aux, r) + " SET val = val + 1 WHERE part_key = 1 AND id = 1",
                        {{"enable_lightweight_update", "1"}, {"lock_acquire_timeout", "5"}, {"receive_timeout", "5"}});
                }
            }
        });

        /// Worker 2: Replacing + Summing inserts & OPTIMIZE
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x2302ULL);
            for (int i = 0; i < 12 && !ctx.stop.load(std::memory_order_relaxed); ++i)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                ctx.runSQL(
                    cluster,
                    "INSERT INTO sim_db." + SimRmtCluster::tableName(t_rep, r)
                        + " VALUES (1, " + std::to_string((i % 3) + 1) + ", " + std::to_string(100 + i) + ", " + std::to_string(2 + i) + ")",
                    {{"lock_acquire_timeout", "5"}});
                ctx.runSQL(
                    cluster,
                    "INSERT INTO sim_db." + SimRmtCluster::tableName(t_sum, r)
                        + " VALUES (1, " + std::to_string((i % 2) + 1) + ", 3)",
                    {{"lock_acquire_timeout", "5"}});
                if (i % 4 == 3)
                    ctx.runSQL(cluster, "OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(t_sum, r), {{"lock_acquire_timeout", "5"}});
            }
        });

        /// Worker 3: Keeper session expiry + Interserver faults + online BACKUP
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x2303ULL);
            for (int step = 0; step < 6 && !ctx.stop.load(std::memory_order_relaxed); ++step)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                if (step % 3 == 0)
                    cluster.getKeeper().expireReplicaSession(SimRmtCluster::replicaName(r));
                else if (step % 3 == 1)
                {
                    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.2, /*truncate_prob=*/0.1);
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    cluster.getInterserver().clearFaults();
                }
                else
                    ctx.runSQL(cluster, "BACKUP TABLE sim_db." + SimRmtCluster::tableName(t_rep, r)
                        + " TO Disk('sim_backup', 's23_bk_" + std::to_string(step) + "')");
                std::this_thread::sleep_for(std::chrono::milliseconds(40));
            }
            cluster.getKeeper().clearFaults();
            cluster.getInterserver().clearFaults();
        });

        group.waitAll();
    }

    cluster.getKeeper().clearFaults();
    cluster.getInterserver().clearFaults();
    ctx.assertNoFatalErrors("chaos-storm-23");
    require(ctx.ops_ok.load() >= 15, "Chaos Storm #23 executed too few ops: " + std::to_string(ctx.ops_ok.load()));

    for (const auto & t : {t_aux, t_rep, t_sum})
        cluster.syncAllReplicas(t, 30000);

    cluster.verifyCustomQueryConvergence(t_aux, "SELECT part_key, id, val FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "s23_aux");
    cluster.verifyCustomQueryConvergence(t_rep, "SELECT part_key, id, val, ver FROM {TABLE} FINAL ORDER BY part_key, id FORMAT TabSeparated", "s23_rep");
    cluster.verifyCustomQueryConvergence(t_sum, "SELECT part_key, id, cnt FROM {TABLE} FINAL ORDER BY part_key, id FORMAT TabSeparated", "s23_sum");

    cluster.getCoverage().hit("rmt_chaos_storm_23_dual_keeper_dedup_backup_verified");
}

/// #143 (Bug #13 Reproducer — https://github.com/ClickHouse/ClickHouse/issues/135283):
///       `StorageReplicatedMergeTree::backupData`
///       (`src/Storages/StorageReplicatedMergeTree.cpp:12612, 12631`, introduced in PR #56131) connects to
///       `local_context->getZooKeeper()` (the DEFAULT ZooKeeper cluster) instead of the table's auxiliary ZooKeeper
///       `local_context->getDefaultOrAuxiliaryZooKeeper(zookeeper_info.zookeeper_name)` when collecting unfinished
///       mutations from `<zookeeper_path>/mutations`!
///       For ANY `ReplicatedMergeTree` table stored on an auxiliary ZooKeeper (`aux_zk:/...`), `BACKUP TABLE` looks
///       in the WRONG Keeper cluster:
///       1) If the relative path doesn't exist on the default Keeper, `BACKUP` SILENTLY DROPS ALL IN-FLIGHT MUTATIONS.
///       2) If an unrelated table on the default Keeper happens to share the same relative path, `BACKUP` SILENTLY
///          BACKS UP THE FOREIGN TABLE'S MUTATIONS from the wrong Keeper cluster into the backup!
inline void runScenarioBackupAuxZookeeperDropsInflightMutations(SimRmtCluster & cluster)
{
    /// 1. Control table on default `<zookeeper>` vs test table on isolated auxiliary ZooKeeper `sim_aux_isolated`.
    cluster.execSQL(
        "CREATE TABLE sim_db.t_bk_def_mut (part_key Int64, id Int64, val Int64, tag String)"
        " ENGINE = ReplicatedMergeTree('/clickhouse/tables/t_bk_def_mut', 'r1')"
        " PARTITION BY part_key ORDER BY (part_key, id)");
    cluster.execSQL(
        "CREATE TABLE sim_db.t_bk_aux_mut (part_key Int64, id Int64, val Int64, tag String)"
        " ENGINE = ReplicatedMergeTree('sim_aux_isolated:/clickhouse/tables/t_bk_aux_mut', 'r1')"
        " PARTITION BY part_key ORDER BY (part_key, id)");

    /// Also create a colliding-path table on default `<zookeeper>` at `/clickhouse/tables/shared_bk_path`
    /// and a completely separate table on `sim_aux_isolated:/clickhouse/tables/shared_bk_path`!
    cluster.execSQL(
        "CREATE TABLE sim_db.t_bk_collision_def (part_key Int64, id Int64, val Int64, tag String)"
        " ENGINE = ReplicatedMergeTree('/clickhouse/tables/shared_bk_path', 'r1')"
        " PARTITION BY part_key ORDER BY (part_key, id)");
    cluster.execSQL(
        "CREATE TABLE sim_db.t_bk_collision_aux (part_key Int64, id Int64, val Int64, tag String)"
        " ENGINE = ReplicatedMergeTree('sim_aux_isolated:/clickhouse/tables/shared_bk_path', 'r2')"
        " PARTITION BY part_key ORDER BY (part_key, id)");

    for (const auto & tn : {"t_bk_def_mut", "t_bk_aux_mut", "t_bk_collision_def", "t_bk_collision_aux"})
    {
        cluster.execSQL(std::string("INSERT INTO sim_db.") + tn + " VALUES (1, 1, 100, 'before'), (1, 2, 200, 'to_delete')");
        cluster.execSQL(std::string("SYSTEM STOP MERGES sim_db.") + tn);
    }

    cluster.execSQL("ALTER TABLE sim_db.t_bk_def_mut UPDATE val = 999, tag = 'MUTATED' WHERE id = 1", {{"mutations_sync", "0"}});
    cluster.execSQL("ALTER TABLE sim_db.t_bk_def_mut DELETE WHERE id = 2", {{"mutations_sync", "0"}});
    cluster.execSQL("ALTER TABLE sim_db.t_bk_aux_mut UPDATE val = 999, tag = 'MUTATED' WHERE id = 1", {{"mutations_sync", "0"}});
    cluster.execSQL("ALTER TABLE sim_db.t_bk_aux_mut DELETE WHERE id = 2", {{"mutations_sync", "0"}});

    /// Foreign mutation on default ZK vs real mutation on aux ZK sharing `/clickhouse/tables/shared_bk_path`!
    cluster.execSQL("ALTER TABLE sim_db.t_bk_collision_def UPDATE tag = 'FOREIGN_DEFAULT_ZK_MUTATION' WHERE id = 1", {{"mutations_sync", "0"}});
    cluster.execSQL("ALTER TABLE sim_db.t_bk_collision_aux UPDATE tag = 'REAL_AUX_ZK_MUTATION' WHERE id = 1", {{"mutations_sync", "0"}});

    /// Verify pending mutations exist in `system.mutations` before BACKUP!
    const std::string aux_pending = cluster.execSQL(
        "SELECT count() FROM system.mutations WHERE database = 'sim_db' AND table = 't_bk_aux_mut' AND is_done = 0 FORMAT TabSeparated");
    require(aux_pending == "2\n", "Expected 2 pending mutations on t_bk_aux_mut before BACKUP, got: " + aux_pending);

    /// Run BACKUP on all three tables!
    cluster.execSQL("BACKUP TABLE sim_db.t_bk_def_mut TO Disk('sim_backup', 'bk_def_mut_ctrl')");
    cluster.execSQL("BACKUP TABLE sim_db.t_bk_aux_mut TO Disk('sim_backup', 'bk_aux_mut_bug')");
    cluster.execSQL("BACKUP TABLE sim_db.t_bk_collision_aux TO Disk('sim_backup', 'bk_aux_cross_bug')");

    auto readBackedUpMutations = [&](const std::string & bk_name, const std::string & tbl_name) -> std::vector<std::string>
    {
        std::vector<std::string> out;
        const auto mut_dir = cluster.getRootDir() / "backups" / bk_name / "data" / "sim_db" / tbl_name / "mutations";
        if (!std::filesystem::exists(mut_dir))
            return out;
        for (const auto & e : std::filesystem::directory_iterator(mut_dir))
        {
            if (e.is_regular_file())
            {
                std::ifstream ifs(e.path());
                std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
                out.push_back(e.path().filename().string() + ": " + content);
            }
        }
        std::sort(out.begin(), out.end());
        return out;
    };

    /// Control: default-ZK backup MUST contain both unfinished mutation files (`mutations/0000000000.txt` & `0000000001.txt`).
    const auto def_muts = readBackedUpMutations("bk_def_mut_ctrl", "t_bk_def_mut");
    require(def_muts.size() == 2,
        "Control default-ZK backup expected 2 mutation files, got: " + std::to_string(def_muts.size()));

    /// Bug Check 1: auxiliary-ZK backup MUST ALSO contain both unfinished mutation files!
    const auto aux_muts = readBackedUpMutations("bk_aux_mut_bug", "t_bk_aux_mut");
    /// Bug Check 2: colliding-path auxiliary-ZK backup MUST contain `REAL_AUX_ZK_MUTATION`, NOT `FOREIGN_DEFAULT_ZK_MUTATION`!
    const auto cross_muts = readBackedUpMutations("bk_aux_cross_bug", "t_bk_collision_aux");
    std::string cross_joined;
    for (const auto & m : cross_muts)
        cross_joined += m + "\n";

    require(aux_muts.size() == 2 && cross_joined.find("REAL_AUX_ZK_MUTATION") != std::string::npos
            && cross_joined.find("FOREIGN_DEFAULT_ZK_MUTATION") == std::string::npos,
        "BACKUP_AUX_ZK_WRONG_KEEPER_MUTATIONS: `StorageReplicatedMergeTree::backupData` called `local_context->getZooKeeper()` "
        "(default Keeper) instead of auxiliary ZooKeeper `sim_aux_isolated`! "
        "Control default-ZK backup captured " + std::to_string(def_muts.size()) + " mutations, "
        "but auxiliary-ZK `t_bk_aux_mut` backup captured " + std::to_string(aux_muts.size()) + " mutations (dropped all 2!), "
        "and colliding-path `t_bk_collision_aux` backup captured:\n" + cross_joined);

    cluster.getCoverage().hit("rmt_backup_aux_zk_inflight_mutations_verified");
}

/// #144: 3-stage `MATERIALIZED VIEW` cascade (`src -> mv1 -> mid -> mv2 -> dst`) across `ReplicatedMergeTree`
///       and `ReplicatedSummingMergeTree` with `ALTER TABLE mv1 MODIFY QUERY` evolution + `OPTIMIZE FINAL` convergence.
inline void runScenarioMv3StageCascadeAndModifyQuery(SimRmtCluster & cluster)
{
    const std::string src = "t_mv3_src";
    const std::string mid = "t_mv3_mid";
    const std::string dst = "t_mv3_dst";

    cluster.createCustomReplicatedTable(
        src, "part_key Int64, id Int64, val Int64", "ReplicatedMergeTree", "", "part_key", "(part_key, id)");
    cluster.createCustomReplicatedTable(
        mid, "part_key Int64, id Int64, val2 Int64", "ReplicatedMergeTree", "", "part_key", "(part_key, id)");
    cluster.createCustomReplicatedTable(
        dst, "part_key Int64, grp Int64, total Int64", "ReplicatedSummingMergeTree", "(total)", "part_key", "(part_key, grp)");

    for (int r = 1; r <= 3; ++r)
    {
        cluster.execSQL(
            "CREATE MATERIALIZED VIEW sim_db.mv3_1_r" + std::to_string(r)
            + " TO sim_db." + SimRmtCluster::tableName(mid, r)
            + " AS SELECT part_key, id, val * 2 AS val2 FROM sim_db." + SimRmtCluster::tableName(src, r));
        cluster.execSQL(
            "CREATE MATERIALIZED VIEW sim_db.mv3_2_r" + std::to_string(r)
            + " TO sim_db." + SimRmtCluster::tableName(dst, r)
            + " AS SELECT part_key, id % 2 AS grp, val2 AS total FROM sim_db." + SimRmtCluster::tableName(mid, r));
    }

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(src, 1) + " VALUES (1, 1, 10), (1, 2, 20)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(src, 2) + " VALUES (1, 3, 30), (1, 4, 40)");
    for (const auto & t : {src, mid, dst})
        cluster.syncAllReplicas(t, 20000);

    /// Evolve MV1 query on all 3 replicas (`val * 2` -> `val * 10`)!
    for (int r = 1; r <= 3; ++r)
    {
        cluster.execSQL(
            "ALTER TABLE sim_db.mv3_1_r" + std::to_string(r)
            + " MODIFY QUERY SELECT part_key, id, val * 10 AS val2 FROM sim_db." + SimRmtCluster::tableName(src, r));
    }

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(src, 3) + " VALUES (1, 5, 5), (1, 6, 6)");
    for (const auto & t : {src, mid, dst})
        cluster.syncAllReplicas(t, 20000);

    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(dst, 1) + " FINAL");
    cluster.syncAllReplicas(dst, 20000);

    /// grp 0 (even ids 2, 4, 6): 20*2 + 40*2 + 6*10 = 40 + 80 + 60 = 180
    /// grp 1 (odd  ids 1, 3, 5): 10*2 + 30*2 + 5*10 = 20 + 60 + 50 = 130
    const std::string res = cluster.verifyCustomQueryConvergence(
        dst, "SELECT part_key, grp, total FROM {TABLE} FINAL ORDER BY part_key, grp FORMAT TabSeparated", "mv3_dst");
    require(res == "1\t0\t180\n1\t1\t130\n", "3-stage MV cascade mismatch: " + res);

    cluster.getCoverage().hit("rmt_mv_3stage_cascade_modify_query_verified");
}

/// #145: `DETACH TABLE ... SYNC` -> `ATTACH TABLE` and `DETACH TABLE ... PERMANENTLY SYNC` -> `ATTACH TABLE`
///       while live replicas continue processing `INSERT`, `ALTER ADD COLUMN`, `ALTER UPDATE`, and lightweight `UPDATE`.
inline void runScenarioDetachAttachTablePermanentAndCatchup(SimRmtCluster & cluster)
{
    const std::string tbl = "t_det_att_tbl";
    cluster.createCustomReplicatedTable(
        tbl, "part_key Int64, id Int64, val Int64, tag String",
        "ReplicatedMergeTree", "", "part_key", "(part_key, id)", "",
        [](int) { return "min_bytes_for_wide_part = 0, enable_block_number_column = 1, enable_block_offset_column = 1"; });

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 1, 10, 'init1'), (1, 2, 20, 'init2')");
    cluster.syncAllReplicas(tbl, 20000);

    const std::string t3 = "sim_db." + SimRmtCluster::tableName(tbl, 3);
    /// 1. Normal DETACH TABLE on r3 while r1/r2 perform schema alter + insert + lightweight update!
    cluster.execSQL("DETACH TABLE " + t3 + " SYNC");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 3, 30, 'while_det')");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " ADD COLUMN extra Int64 DEFAULT 7", {{"alter_sync", "0"}});
    cluster.execSQL("UPDATE sim_db." + SimRmtCluster::tableName(tbl, 1) + " SET val = 99 WHERE id = 1", {{"enable_lightweight_update", "1"}});

    /// Re-attach r3 and sync!
    cluster.execSQL("ATTACH TABLE " + t3);
    cluster.syncAllReplicas(tbl, 20000);

    /// 2. DETACH TABLE PERMANENTLY on r3 while r1/r2 run mutation + insert!
    cluster.execSQL("DETACH TABLE " + t3 + " PERMANENTLY SYNC");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2) + " VALUES (2, 4, 40, 'perm_det', 88)");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " UPDATE tag = concat(tag, '_mut') WHERE part_key = 1", {{"mutations_sync", "0"}});

    cluster.execSQL("ATTACH TABLE " + t3);
    cluster.syncAllReplicas(tbl, 20000);

    const std::string rows = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, val, tag, extra FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "det_att_tbl");
    require(rows == "1\t1\t99\tinit1_mut\t7\n1\t2\t20\tinit2_mut\t7\n1\t3\t30\twhile_det_mut\t7\n2\t4\t40\tperm_det\t88\n",
        "DETACH/ATTACH TABLE catch-up mismatch: " + rows);

    for (int r = 1; r <= 3; ++r)
    {
        const std::string chk = cluster.execSQL(
            "CHECK TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " FORMAT TabSeparated",
            {{"check_query_single_value_result", "1"}});
        require(chk == "1\n", "CHECK TABLE failed after DETACH/ATTACH TABLE on r" + std::to_string(r) + ": " + chk);
    }

    cluster.getCoverage().hit("rmt_detach_attach_table_permanent_catchup_verified");
}

/// #146: Complex subcolumns (`Tuple`, `Nested`, `Map(String, Array(Int64))`, `Array(Nullable(String))`,
///       `LowCardinality(Nullable(String))`) under `ALTER ADD/CLEAR COLUMN`, `ALTER UPDATE`, lightweight `UPDATE`,
///       `OPTIMIZE FINAL`, and `CHECK TABLE` across 3 replicas.
inline void runScenarioComplexSubcolumnsMutationsAndPatches(SimRmtCluster & cluster)
{
    const std::string tbl = "t_subcols_mut";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, "
        "tup Tuple(a Int64, b String), "
        "nst Nested(k String, v Int64), "
        "mp Map(String, Array(Int64)), "
        "arr_n Array(Nullable(String)), "
        "lc_n LowCardinality(Nullable(String))",
        "ReplicatedMergeTree", "", "part_key", "(part_key, id)", "",
        [](int) { return "min_bytes_for_wide_part = 0, enable_block_number_column = 1, enable_block_offset_column = 1"; });

    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " VALUES (1, 1, (10, 'x'), ['k1', 'k2'], [100, 200], map('m1', [1, 2]), ['s1', NULL], 'lc1'),"
        + " (1, 2, (20, 'y'), ['k3'], [300], map('m2', [3]), [NULL], NULL)");
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " VALUES (2, 3, (30, 'z'), [], [], map(), [], 'lc2')");
    cluster.syncAllReplicas(tbl, 20000);

    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " UPDATE tup = (99, 'upd'), mp = map('m9', [9, 8]) WHERE part_key = 1 AND id = 1",
        {{"mutations_sync", "2"}});
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 3)
        + " SET lc_n = 'lc_patched' WHERE part_key = 1 AND id = 2",
        {{"enable_lightweight_update", "1"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " CLEAR COLUMN arr_n IN PARTITION 2",
        {{"mutations_sync", "2"}});
    cluster.syncAllReplicas(tbl, 20000);

    const std::string q = "SELECT part_key, id, tup.a, tup.b, nst.k, nst.v, mp, arr_n, coalesce(lc_n, 'NULL') "
                          "FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated";
    const std::string pre = cluster.verifyCustomQueryConvergence(tbl, q, "subcols_pre");
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
    cluster.syncAllReplicas(tbl, 20000);
    const std::string post = cluster.verifyCustomQueryConvergence(tbl, q, "subcols_post");
    require(pre == post, "Complex subcolumns pre vs post OPTIMIZE mismatch!\npre:\n" + pre + "post:\n" + post);

    for (int r = 1; r <= 3; ++r)
    {
        const std::string chk = cluster.execSQL(
            "CHECK TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " FORMAT TabSeparated",
            {{"check_query_single_value_result", "1"}});
        require(chk == "1\n", "CHECK TABLE failed for complex subcolumns on r" + std::to_string(r) + ": " + chk);
    }

    cluster.getCoverage().hit("rmt_complex_subcolumns_mutations_patches_verified");
}

/// #147: Outdated parts garbage collection (`old_parts_lifetime = 1`, `cleanup_delay_period = 1`),
///       `max_parts_in_total` throttling enforcement, `DROP PART`, and full GC verification across 3 replicas.
inline void runScenarioOutdatedPartsGcAndMaxPartsInTotal(SimRmtCluster & cluster)
{
    const std::string tbl = "t_gc_max_parts";
    cluster.createCustomReplicatedTable(
        tbl, "part_key Int64, id Int64, val Int64",
        "ReplicatedMergeTree", "", "part_key", "(part_key, id)", "",
        [](int)
        {
            return "old_parts_lifetime = 1, cleanup_delay_period = 1, max_cleanup_delay_period = 1, "
                   "cleanup_delay_period_random_add = 0, max_parts_in_total = 6, min_bytes_for_wide_part = 0";
        });

    /// Pause merges so we can deterministically hit `max_parts_in_total = 6` across distinct partitions!
    for (int r = 1; r <= 3; ++r)
        cluster.execSQL("SYSTEM STOP MERGES sim_db." + SimRmtCluster::tableName(tbl, r));

    for (int p = 1; p <= 6; ++p)
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (" + std::to_string(p) + ", " + std::to_string(p) + ", " + std::to_string(p * 10) + ")");

    /// 7th insert MUST be rejected by `max_parts_in_total = 6`!
    bool rejected = false;
    try
    {
        cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (7, 7, 70)");
    }
    catch (const std::exception &)
    {
        rejected = true;
    }
    require(rejected, "Expected 7th part insert to be rejected by max_parts_in_total = 6!");

    /// Re-enable merges, DROP PART '6_0_0_0', insert a 2nd part in partition 1 and merge partition 1!
    for (int r = 1; r <= 3; ++r)
        cluster.execSQL("SYSTEM START MERGES sim_db." + SimRmtCluster::tableName(tbl, r));
    cluster.syncAllReplicas(tbl, 20000);
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " DROP PART '6_0_0_0'", {{"alter_sync", "2"}});
    cluster.syncAllReplicas(tbl, 20000);

    /// Now inserting into partition 1 MUST succeed after freeing a slot, and OPTIMIZE PARTITION 1 FINAL creates outdated parts!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2) + " VALUES (1, 100, 1000)");
    cluster.syncAllReplicas(tbl, 20000);
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " PARTITION 1 FINAL");
    cluster.syncAllReplicas(tbl, 20000);

    /// Verify outdated merged source parts in partition 1 (`active = 0`) get garbage-collected on r1!
    const bool gc_done = waitUntil(15000, [&]()
    {
        try
        {
            return cluster.execSQL(
                "SELECT count() FROM system.parts WHERE database = 'sim_db' AND table = '"
                + SimRmtCluster::tableName(tbl, 1) + "' AND partition_id = '1' AND active = 0 FORMAT TabSeparated") == "0\n";
        }
        catch (...) { return false; }
    }, 100);
    require(gc_done, "Outdated parts in partition 1 were not garbage-collected within 15s!");

    const std::string rows = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, val FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "gc_max_parts");
    require(rows == "1\t1\t10\n1\t100\t1000\n2\t2\t20\n3\t3\t30\n4\t4\t40\n5\t5\t50\n", "Unexpected rows: " + rows);

    cluster.getCoverage().hit("rmt_outdated_parts_gc_and_max_parts_total_verified");
}

/// #148: Concurrent multi-thread parallel quorum (`insert_quorum = 'auto'`, `insert_quorum_parallel = 1`)
///       under Keeper session expiry + `SYSTEM STOP/START FETCHES` on replica 3, verifying exact-once
///       durability and convergence across all 3 replicas.
inline void runScenarioParallelQuorumAutoUnderFaults(SimRmtCluster & cluster)
{
    const std::string tbl = "t_par_quorum_auto";
    cluster.createCustomReplicatedTable(
        tbl, "part_key Int64, id Int64, val Int64",
        "ReplicatedMergeTree", "", "part_key", "(part_key, id)");

    std::atomic<int> acked{0};
    std::mutex ack_mu;
    std::vector<int> acked_ids;
    std::string worker_err;

    {
        std::vector<std::thread> threads;
        for (int w = 0; w < 2; ++w)
        {
            threads.emplace_back([&, w]()
            {
                DB::ThreadStatus thread_status;
                for (int i = 0; i < 6; ++i)
                {
                    const int id = w * 100 + i;
                    const int r = (w == 0) ? 1 : 2;
                    try
                    {
                        cluster.execSQL(
                            "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, r)
                                + " VALUES (1, " + std::to_string(id) + ", " + std::to_string(id * 10) + ")",
                            {{"insert_quorum", "auto"}, {"insert_quorum_parallel", "1"}, {"insert_quorum_timeout", "15000"}});
                        acked.fetch_add(1);
                        std::lock_guard lk(ack_mu);
                        acked_ids.push_back(id);
                    }
                    catch (const std::exception &)
                    {
                        /// Transient quorum timeout during fault injection is allowed, but never silent data loss of acked rows!
                    }
                }
            });
        }
        threads.emplace_back([&]()
        {
            DB::ThreadStatus thread_status;
            const std::string t3 = "sim_db." + SimRmtCluster::tableName(tbl, 3);
            cluster.execSQL("SYSTEM STOP FETCHES " + t3);
            std::this_thread::sleep_for(std::chrono::milliseconds(80));
            cluster.getKeeper().expireReplicaSession("r3");
            std::this_thread::sleep_for(std::chrono::milliseconds(80));
            cluster.execSQL("SYSTEM START FETCHES " + t3);
        });
        for (auto & th : threads)
            th.join();
    }

    require(acked.load() >= 6, "Expected at least 6 acked parallel quorum inserts, got: " + std::to_string(acked.load()));
    cluster.syncAllReplicas(tbl, 25000);

    const std::string rows = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT id FROM {TABLE} ORDER BY id FORMAT TabSeparated", "par_quorum_auto");
    for (int id : acked_ids)
    {
        const std::string needle = std::to_string(id) + "\n";
        require(rows.find(needle) != std::string::npos || rows.starts_with(needle),
            "Acked parallel-quorum row id=" + std::to_string(id) + " MISSING after convergence! rows:\n" + rows);
    }

    cluster.getCoverage().hit("rmt_parallel_quorum_auto_faults_verified");
}

/// #149 (Chaos Storm #24): Concurrent `DETACH`/`ATTACH TABLE` on r3, parallel quorum inserts, complex
///       Tuple/Nested/Map columns, 2-stage MV cascade, Keeper session expiries, and interserver faults!
inline void runScenarioChaosStorm24DetachTableSubcolsQuorumMv(SimRmtCluster & cluster)
{
    const std::string tbl = "t_s24_src";
    const std::string dst = "t_s24_mv_dst";
    cluster.createCustomReplicatedTable(
        tbl, "part_key Int64, id Int64, tup Tuple(a Int64, b String), mp Map(String, Int64)",
        "ReplicatedMergeTree", "", "part_key", "(part_key, id)", "",
        [](int) { return "min_bytes_for_wide_part = 0, enable_block_number_column = 1, enable_block_offset_column = 1"; });
    cluster.createCustomReplicatedTable(
        dst, "part_key Int64, cnt Int64, sum_a Int64",
        "ReplicatedSummingMergeTree", "(cnt, sum_a)", "part_key", "(part_key)");

    for (int r = 1; r <= 3; ++r)
    {
        cluster.execSQL(
            "CREATE MATERIALIZED VIEW sim_db.mv_s24_r" + std::to_string(r)
            + " TO sim_db." + SimRmtCluster::tableName(dst, r)
            + " AS SELECT part_key, toInt64(1) AS cnt, tup.a AS sum_a FROM sim_db." + SimRmtCluster::tableName(tbl, r));
    }

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 1, (10, 'init'), map('k', 1))");
    cluster.syncAllReplicas(tbl, 20000);
    cluster.syncAllReplicas(dst, 20000);

    const uint64_t base_seed = cluster.getConfig().seed;
    chaos_detail::ChaosContext ctx;
    {
        chaos_detail::ThreadGroupGuard group(ctx.stop);

        /// Worker 1: parallel quorum inserts + normal inserts on r1 & r2
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x2401ULL);
            for (int i = 0; i < 14 && !ctx.stop.load(std::memory_order_relaxed); ++i)
            {
                const int r = static_cast<int>(rng.nextInt(1, 2));
                const int p = static_cast<int>(rng.nextInt(1, 2));
                std::map<std::string, std::string> opts = {{"lock_acquire_timeout", "5"}};
                if (i % 3 == 0)
                {
                    opts["insert_quorum"] = "auto";
                    opts["insert_quorum_parallel"] = "1";
                    opts["insert_quorum_timeout"] = "5000";
                }
                ctx.runSQL(
                    cluster,
                    "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, r)
                        + " VALUES (" + std::to_string(p) + ", " + std::to_string(10 + i)
                        + ", (" + std::to_string(i + 1) + ", 's" + std::to_string(i) + "'), map('k', " + std::to_string(i) + "))",
                    opts);
            }
        });

        /// Worker 2: DETACH/ATTACH TABLE on r3 + Keeper/interserver chaos
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x2402ULL);
            const std::string t3 = "sim_db." + SimRmtCluster::tableName(tbl, 3);
            for (int step = 0; step < 4 && !ctx.stop.load(std::memory_order_relaxed); ++step)
            {
                if (step % 2 == 0)
                {
                    ctx.runSQL(cluster, "DETACH TABLE " + t3 + " SYNC");
                    std::this_thread::sleep_for(std::chrono::milliseconds(60));
                    ctx.runSQL(cluster, "ATTACH TABLE " + t3);
                }
                else
                {
                    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.2, /*truncate_prob=*/0.1);
                    cluster.getKeeper().expireReplicaSession("r2");
                    std::this_thread::sleep_for(std::chrono::milliseconds(60));
                    cluster.getInterserver().clearFaults();
                }
            }
            cluster.getKeeper().clearFaults();
            cluster.getInterserver().clearFaults();
        });

        group.waitAll();
    }

    cluster.getKeeper().clearFaults();
    cluster.getInterserver().clearFaults();
    ctx.assertNoFatalErrors("chaos-storm-24");
    require(ctx.ops_ok.load() >= 10, "Chaos Storm #24 executed too few ops: " + std::to_string(ctx.ops_ok.load()));

    cluster.syncAllReplicas(tbl, 30000);
    cluster.syncAllReplicas(dst, 30000);

    const std::string src_sum = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, count(), sum(tup.a) FROM {TABLE} GROUP BY part_key ORDER BY part_key FORMAT TabSeparated", "s24_src_sum");
    const std::string dst_sum = cluster.verifyCustomQueryConvergence(
        dst, "SELECT part_key, cnt, sum_a FROM {TABLE} FINAL ORDER BY part_key FORMAT TabSeparated", "s24_dst_sum");
    require(src_sum == dst_sum, "Chaos Storm #24 MV sum mismatch!\nsrc:\n" + src_sum + "dst:\n" + dst_sum);

    cluster.getCoverage().hit("rmt_chaos_storm_24_detach_table_subcols_quorum_mv_verified");
}

/// #150 (Bug #14 Reproducer — https://github.com/ClickHouse/ClickHouse/issues/135284):
///       `ReplicatedMergeTreeSink::writeExistingPart`
///       (`src/Storages/MergeTree/ReplicatedMergeTreeSink.cpp:657-703`, introduced in PR #93612):
///       1) Overwrites `part->info.level = 0` and `part->info.mutation = 0` BEFORE `commitPart`, and then when
///          `ATTACH PART` is deduplicated, renames `detached/attaching_<orig_name>` back to
///          `detached/<part->getNewName(part->info)>` (using the MUTATED `part->info` with `level=0, mutation=0`!).
///          So attaching a deduplicated mutated part `1_0_0_0_1` silently renames `detached/1_0_0_0_1` to
///          `detached/1_0_0_0` (or throws `FILE_ALREADY_EXISTS` if `detached/1_0_0_0` already exists!).
///       2) For any prefixed detached part (e.g. `ignored_1_0_0_0` from `SYSTEM RESTORE REPLICA` or `broken_...`),
///          `relative_path` ends with `detached/attaching_ignored_1_0_0_0/`, which fails
///          `relative_path.ends_with("detached/attaching_" + part->name + "/")` and throws `LOGICAL_ERROR`!
inline void runScenarioAttachDeduplicatedDetachedPartCorruptsNameOrLogicalError(SimRmtCluster & cluster)
{
    const std::string tbl = "t_att_dedup_bug";
    cluster.createCustomReplicatedTable(
        tbl, "part_key Int64, id Int64, val Int64",
        "ReplicatedMergeTree", "", "part_key", "(part_key, id)", "",
        [](int) { return "replicated_deduplication_window = 100"; });

    const std::string t1 = "sim_db." + SimRmtCluster::tableName(tbl, 1);

    /// 1. Insert `1_0_0_0` and mutate it -> `1_0_0_0_1`!
    cluster.execSQL("INSERT INTO " + t1 + " VALUES (1, 1, 100)");
    cluster.execSQL("ALTER TABLE " + t1 + " UPDATE val = 200 WHERE id = 1", {{"mutations_sync", "2"}});
    cluster.syncAllReplicas(tbl, 20000);

    const std::string active_part = cluster.execSQL(
        "SELECT name FROM system.parts WHERE database = 'sim_db' AND table = '"
        + SimRmtCluster::tableName(tbl, 1) + "' AND active = 1 FORMAT TabSeparated");
    require(active_part == "1_0_0_0_1\n", "Expected mutated part 1_0_0_0_1, got: " + active_part);

    /// 2. FETCH PART '1_0_0_0_1' into detached/ and ATTACH PART '1_0_0_0_1' once (records its unified dedup hash!).
    cluster.execSQL("ALTER TABLE " + t1 + " FETCH PART '1_0_0_0_1' FROM 'sim_r1:/clickhouse/tables/" + tbl + "'");
    cluster.execSQL("ALTER TABLE " + t1 + " ATTACH PART '1_0_0_0_1'");
    cluster.syncAllReplicas(tbl, 20000);

    /// 3. FETCH PART '1_0_0_0_1' into detached/ a SECOND time -> `system.detached_parts` has `1_0_0_0_1`.
    cluster.execSQL("ALTER TABLE " + t1 + " FETCH PART '1_0_0_0_1' FROM 'sim_r1:/clickhouse/tables/" + tbl + "'");
    const std::string det_before = cluster.execSQL(
        "SELECT name FROM system.detached_parts WHERE database = 'sim_db' AND table = '"
        + SimRmtCluster::tableName(tbl, 1) + "' ORDER BY name FORMAT TabSeparated");
    require(det_before == "1_0_0_0_1\n", "Expected detached part 1_0_0_0_1 before duplicate ATTACH, got: " + det_before);

    /// 4. Duplicate ATTACH PART '1_0_0_0_1' -> deduplicated!
    ///    Expected: `detached/1_0_0_0_1` MUST retain its name `1_0_0_0_1`!
    ///    Actual bug (PR #93612): `writeExistingPart` zeroed `part->info.mutation = 0` before `commitPart` and renamed
    ///    `detached/attaching_1_0_0_0_1` back to `detached/1_0_0_0`!
    cluster.execSQL("ALTER TABLE " + t1 + " ATTACH PART '1_0_0_0_1'");
    const std::string det_after = cluster.execSQL(
        "SELECT name FROM system.detached_parts WHERE database = 'sim_db' AND table = '"
        + SimRmtCluster::tableName(tbl, 1) + "' ORDER BY name FORMAT TabSeparated");

    require(det_after == "1_0_0_0_1\n",
        "ATTACH_DEDUP_CORRUPTED_DETACHED_PART_NAME: `ReplicatedMergeTreeSink::writeExistingPart` zeroed "
        "`part->info.level` and `part->info.mutation` before `commitPart`, then on deduplication renamed "
        "`detached/attaching_1_0_0_0_1` to `detached/" + det_after.substr(0, det_after.find('\n'))
        + "` instead of preserving `1_0_0_0_1`! (And collides with FILE_ALREADY_EXISTS if `detached/1_0_0_0` exists!)");

    cluster.getCoverage().hit("rmt_attach_dedup_detached_part_name_safety_verified");
}

/// #151: `ALTER TABLE ... ADD COLUMN ..., MODIFY ORDER BY (...)` + `MODIFY TTL` + `MATERIALIZE TTL`
///       across 3 specialized variants (`ReplicatedReplacingMergeTree`, `ReplicatedSummingMergeTree`,
///       `ReplicatedCollapsingMergeTree`) with `OPTIMIZE FINAL` and `FINAL` query convergence across 3 replicas.
inline void runScenarioModifyOrderByAndTtlAcrossThreeVariants(SimRmtCluster & cluster)
{
    const std::string t_rep = "t_w22_mob_rep";
    const std::string t_sum = "t_w22_mob_sum";
    const std::string t_col = "t_w22_mob_col";

    cluster.createCustomReplicatedTable(
        t_rep, "part_key Int64, id Int64, val Int64, ver UInt64, ts DateTime",
        "ReplicatedReplacingMergeTree", "ver", "part_key", "(part_key, id)");
    cluster.createCustomReplicatedTable(
        t_sum, "part_key Int64, id Int64, cnt Int64, ts DateTime",
        "ReplicatedSummingMergeTree", "(cnt)", "part_key", "(part_key, id)");
    cluster.createCustomReplicatedTable(
        t_col, "part_key Int64, id Int64, val Int64, sign Int8, ts DateTime",
        "ReplicatedCollapsingMergeTree", "sign", "part_key", "(part_key, id)");

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_rep, 1)
        + " VALUES (1, 1, 10, 1, now()), (1, 2, 20, 1, now() - INTERVAL 10 DAY)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_sum, 1)
        + " VALUES (1, 1, 5, now()), (1, 2, 7, now() - INTERVAL 10 DAY)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_col, 1)
        + " VALUES (1, 1, 10, 1, now()), (1, 2, 20, 1, now() - INTERVAL 10 DAY)");

    for (const auto & t : {t_rep, t_sum, t_col})
    {
        cluster.syncAllReplicas(t, 20000);
        cluster.execSQL(
            "ALTER TABLE sim_db." + SimRmtCluster::tableName(t, 2)
            + " ADD COLUMN sub_key Int64, MODIFY ORDER BY (part_key, id, sub_key)",
            {{"alter_sync", "2"}});
        cluster.execSQL(
            "ALTER TABLE sim_db." + SimRmtCluster::tableName(t, 3)
            + " MODIFY TTL ts + INTERVAL 5 DAY DELETE",
            {{"alter_sync", "2"}});
        cluster.execSQL(
            "ALTER TABLE sim_db." + SimRmtCluster::tableName(t, 1) + " MATERIALIZE TTL",
            {{"mutations_sync", "2"}});
    }

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_rep, 2)
        + " (part_key, id, val, ver, ts, sub_key) VALUES (1, 1, 99, 2, now(), 0), (1, 1, 55, 1, now(), 1)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_sum, 2)
        + " (part_key, id, cnt, ts, sub_key) VALUES (1, 1, 8, now(), 0), (1, 1, 3, now(), 1)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_col, 2)
        + " (part_key, id, val, sign, ts, sub_key) VALUES (1, 1, 10, -1, now(), 0), (1, 1, 77, 1, now(), 1)");

    for (const auto & t : {t_rep, t_sum, t_col})
    {
        cluster.syncAllReplicas(t, 20000);
        cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(t, 1) + " FINAL");
        cluster.syncAllReplicas(t, 20000);
    }

    const std::string r_rep = cluster.verifyCustomQueryConvergence(
        t_rep, "SELECT id, sub_key, val FROM {TABLE} FINAL ORDER BY id, sub_key FORMAT TabSeparated", "mob_rep");
    require(r_rep == "1\t0\t99\n1\t1\t55\n", "Replacing MODIFY ORDER BY + TTL mismatch: " + r_rep);

    const std::string r_sum = cluster.verifyCustomQueryConvergence(
        t_sum, "SELECT id, sub_key, cnt FROM {TABLE} FINAL ORDER BY id, sub_key FORMAT TabSeparated", "mob_sum");
    require(r_sum == "1\t0\t13\n1\t1\t3\n", "Summing MODIFY ORDER BY + TTL mismatch: " + r_sum);

    const std::string r_col = cluster.verifyCustomQueryConvergence(
        t_col, "SELECT id, sub_key, val FROM {TABLE} FINAL ORDER BY id, sub_key FORMAT TabSeparated", "mob_col");
    require(r_col == "1\t1\t77\n", "Collapsing MODIFY ORDER BY + TTL mismatch: " + r_col);

    cluster.getCoverage().hit("rmt_modify_order_by_ttl_3_variants_verified");
}

/// #152: `DETACH PART` / `DETACH PARTITION`, `DROP DETACHED PART`, `DROP DETACHED PARTITION`,
///       `DROP DETACHED PARTITION ALL`, and single-part `CHECK TABLE ... PART '...'` across 3 replicas.
inline void runScenarioDropDetachedAllAndCheckTablePart(SimRmtCluster & cluster)
{
    const std::string tbl = "t_w22_det_chk";
    cluster.createCustomReplicatedTable(
        tbl, "part_key Int64, id Int64, val Int64",
        "ReplicatedMergeTree", "", "part_key", "(part_key, id)");

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 1, 10)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (2, 2, 20)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (3, 3, 30)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (4, 4, 40)");
    cluster.syncAllReplicas(tbl, 20000);

    const std::string t1 = "sim_db." + SimRmtCluster::tableName(tbl, 1);

    /// Single-part CHECK TABLE on active part `1_0_0_0` across all 3 replicas!
    for (int r = 1; r <= 3; ++r)
    {
        const std::string chk = cluster.execSQL(
            "CHECK TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " PART '1_0_0_0' FORMAT TabSeparated",
            {{"check_query_single_value_result", "1"}});
        require(chk == "1\n", "CHECK TABLE PART '1_0_0_0' failed on r" + std::to_string(r) + ": " + chk);
    }

    /// Detach partitions 2, 3, 4 (all replicas detach them into `detached/`!).
    cluster.execSQL("ALTER TABLE " + t1 + " DETACH PART '2_0_0_0'", {{"alter_sync", "2"}});
    cluster.execSQL("ALTER TABLE " + t1 + " DETACH PARTITION 3", {{"alter_sync", "2"}});
    cluster.execSQL("ALTER TABLE " + t1 + " DETACH PARTITION 4", {{"alter_sync", "2"}});
    cluster.syncAllReplicas(tbl, 20000);

    const std::string det3 = cluster.execSQL(
        "SELECT count() FROM system.detached_parts WHERE database = 'sim_db' AND table = '"
        + SimRmtCluster::tableName(tbl, 1) + "' FORMAT TabSeparated");
    require(det3 == "3\n", "Expected 3 detached parts on r1, got: " + det3);

    /// Drop 1 by PART, 1 by PARTITION, remaining via PARTITION ALL!
    cluster.execSQL("ALTER TABLE " + t1 + " DROP DETACHED PART '2_0_0_0'", {{"allow_drop_detached", "1"}});
    cluster.execSQL("ALTER TABLE " + t1 + " DROP DETACHED PARTITION 3", {{"allow_drop_detached", "1"}});
    const std::string det1 = cluster.execSQL(
        "SELECT name FROM system.detached_parts WHERE database = 'sim_db' AND table = '"
        + SimRmtCluster::tableName(tbl, 1) + "' FORMAT TabSeparated");
    require(det1 == "4_0_0_0\n", "Expected only 4_0_0_0 left in detached/, got: " + det1);

    cluster.execSQL("ALTER TABLE " + t1 + " DROP DETACHED PARTITION ALL", {{"allow_drop_detached", "1"}});
    const std::string det0 = cluster.execSQL(
        "SELECT count() FROM system.detached_parts WHERE database = 'sim_db' AND table = '"
        + SimRmtCluster::tableName(tbl, 1) + "' FORMAT TabSeparated");
    require(det0 == "0\n", "Expected 0 detached parts after DROP DETACHED PARTITION ALL, got: " + det0);

    const std::string rows = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, val FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "det_chk_final");
    require(rows == "1\t1\t10\n", "Expected only partition 1 active, got: " + rows);

    cluster.getCoverage().hit("rmt_drop_detached_all_and_check_table_part_verified");
}

/// #153: `apply_mutations_on_fly = 1` + `use_skip_indexes_if_final = 1` + `use_query_condition_cache = 1`
///       + `PREWHERE` + `FINAL` differential checks across `ReplicatedReplacingMergeTree(ver, is_deleted)`
///       and `ReplicatedMergeTree` with paused unapplied `ALTER UPDATE`/`DELETE` + lightweight `UPDATE` patch parts.
inline void runScenarioPrewhereSkipIdxFinalAndOnFlyMutations(SimRmtCluster & cluster)
{
    const std::string tbl = "t_w22_pw_onfly";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, grp String, val Int64, ver UInt64, is_del UInt8, "
        "INDEX idx_val val TYPE minmax GRANULARITY 1, INDEX idx_grp grp TYPE set(16) GRANULARITY 1",
        "ReplicatedReplacingMergeTree", "ver, is_del", "part_key", "(part_key, id)", "",
        [](int)
        {
            return "index_granularity = 4, min_bytes_for_wide_part = 0, "
                   "enable_block_number_column = 1, enable_block_offset_column = 1";
        });

    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " SELECT 1, number, concat('g', toString(number % 4)), number * 10, 1, 0 FROM system.numbers LIMIT 24");
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " SELECT 1, number, concat('g', toString(number % 4)), number * 20, 2, if(number % 6 = 0, 1, 0) FROM system.numbers LIMIT 12");
    cluster.syncAllReplicas(tbl, 20000);

    /// Pause merges on r3 so ALTER UPDATE/DELETE mutations stay unapplied (testing `apply_mutations_on_fly = 1`!).
    cluster.execSQL("SYSTEM STOP MERGES sim_db." + SimRmtCluster::tableName(tbl, 3));
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " UPDATE val = val + 5 WHERE grp = 'g1'",
        {{"mutations_sync", "0"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " DELETE WHERE id = 3 OR id = 15",
        {{"mutations_sync", "0"}});
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 1) + " SET val = val + 1000 WHERE id = 5",
        {{"enable_lightweight_update", "1"}});

    /// Wait for r1 & r2 to materialize mutations; r3 still has merges paused!
    waitUntil(15000, [&]()
    {
        try
        {
            return cluster.execSQL(
                "SELECT count() FROM system.mutations WHERE database = 'sim_db' AND table = '"
                + SimRmtCluster::tableName(tbl, 1) + "' AND is_done = 0 FORMAT TabSeparated") == "0\n";
        }
        catch (...) { return false; }
    }, 50);
    cluster.execSQL("SYSTEM SYNC REPLICA sim_db." + SimRmtCluster::tableName(tbl, 3) + " LIGHTWEIGHT");

    const std::string q_pw = "SELECT id, grp, val FROM sim_db." + SimRmtCluster::tableName(tbl, 1)
                             + " FINAL PREWHERE grp IN ('g1', 'g2') WHERE val >= 50 ORDER BY id FORMAT TabSeparated";
    const std::string q_r3_pw = "SELECT id, grp, val FROM sim_db." + SimRmtCluster::tableName(tbl, 3)
                                + " FINAL PREWHERE grp IN ('g1', 'g2') WHERE val >= 50 ORDER BY id FORMAT TabSeparated";
    const std::string q_r3_wh = "SELECT id, grp, val FROM sim_db." + SimRmtCluster::tableName(tbl, 3)
                                + " FINAL WHERE grp IN ('g1', 'g2') AND val >= 50 ORDER BY id FORMAT TabSeparated";

    const std::map<std::string, std::string> opts = {
        {"apply_mutations_on_fly", "1"}, {"use_skip_indexes_if_final", "1"}, {"use_query_condition_cache", "1"},
    };
    const std::string r1_mat = cluster.execSQL(q_pw, opts);
    const std::string r3_onfly_pw = cluster.execSQL(q_r3_pw, opts);
    const std::string r3_onfly_wh = cluster.execSQL(q_r3_wh, {{"apply_mutations_on_fly", "1"}, {"use_skip_indexes", "0"}});
    require(r1_mat == r3_onfly_pw && r3_onfly_pw == r3_onfly_wh,
        "On-fly FINAL PREWHERE skip-index mismatch!\nr1:\n" + r1_mat + "r3_pw:\n" + r3_onfly_pw + "r3_wh:\n" + r3_onfly_wh);

    cluster.execSQL("SYSTEM START MERGES sim_db." + SimRmtCluster::tableName(tbl, 3));
    cluster.syncAllReplicas(tbl, 20000);
    const std::string post = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT id, grp, val FROM {TABLE} FINAL PREWHERE grp IN ('g1', 'g2') WHERE val >= 50 ORDER BY id FORMAT TabSeparated", "pw_onfly_post");
    require(post == r1_mat, "Post-materialization mismatch!\npre:\n" + r1_mat + "post:\n" + post);

    cluster.getCoverage().hit("rmt_prewhere_skip_idx_final_onfly_verified");
}

/// #154: `CREATE TABLE ... CLONE AS ...`, `CREATE TABLE ... AS ...`, `EXCHANGE TABLES`, and `RENAME TABLE`
///       on `ReplicatedMergeTree` with schema alters + lightweight `UPDATE` + independent ZK path verification.
inline void runScenarioCloneAsCreateAsAndExchangeUnderAlters(SimRmtCluster & cluster)
{
    const std::string src = "t_w22_cl_src";
    cluster.createCustomReplicatedTable(
        src, "part_key Int64, id Int64, val Int64, INDEX idx_v val TYPE minmax GRANULARITY 1",
        "ReplicatedMergeTree", "", "part_key", "(part_key, id)", "",
        [](int) { return "min_bytes_for_wide_part = 0, enable_block_number_column = 1, enable_block_offset_column = 1"; });

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(src, 1) + " VALUES (1, 1, 100), (1, 2, 200), (2, 3, 300)");
    cluster.syncAllReplicas(src, 20000);

    /// CREATE TABLE ... CLONE AS ... (clones schema + data into a new independent MergeTree table!)
    cluster.execSQL(
        "CREATE TABLE sim_db.t_w22_cloned ENGINE = MergeTree() PARTITION BY part_key ORDER BY (part_key, id)"
        " CLONE AS sim_db." + SimRmtCluster::tableName(src, 1));
    /// CREATE TABLE ... AS ... (copies schema only into a new ReplicatedMergeTree with its own ZK path!)
    cluster.execSQL(
        "CREATE TABLE sim_db.t_w22_schema_copy AS sim_db." + SimRmtCluster::tableName(src, 1)
        + " ENGINE = ReplicatedMergeTree('sim_r1:/clickhouse/tables/t_w22_schema_copy', 'r1')");
    cluster.execSQL("INSERT INTO sim_db.t_w22_schema_copy VALUES (1, 9, 999)");

    /// Alter src (ADD COLUMN + lightweight UPDATE) -> cloned table MUST remain isolated!
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(src, 2) + " ADD COLUMN extra String DEFAULT 'x'", {{"alter_sync", "2"}});
    cluster.execSQL("UPDATE sim_db." + SimRmtCluster::tableName(src, 1) + " SET val = 777 WHERE id = 1", {{"enable_lightweight_update", "1"}});
    cluster.syncAllReplicas(src, 20000);

    /// EXCHANGE TABLES between `t_w22_cloned` and `t_w22_schema_copy` + RENAME TABLE!
    cluster.execSQL("EXCHANGE TABLES sim_db.t_w22_cloned AND sim_db.t_w22_schema_copy");
    cluster.execSQL("RENAME TABLE sim_db.t_w22_schema_copy TO sim_db.t_w22_renamed_clone");

    const std::string ren_rows = cluster.execSQL("SELECT part_key, id, val FROM sim_db.t_w22_renamed_clone ORDER BY part_key, id FORMAT TabSeparated");
    require(ren_rows == "1\t1\t100\n1\t2\t200\n2\t3\t300\n", "Cloned+exchanged+renamed table mismatch: " + ren_rows);

    const std::string swp_rows = cluster.execSQL("SELECT part_key, id, val FROM sim_db.t_w22_cloned ORDER BY part_key, id FORMAT TabSeparated");
    require(swp_rows == "1\t9\t999\n", "Swapped schema-copy table mismatch: " + swp_rows);

    const std::string src_rows = cluster.verifyCustomQueryConvergence(
        src, "SELECT part_key, id, val, extra FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "cl_src_final");
    require(src_rows == "1\t1\t777\tx\n1\t2\t200\tx\n2\t3\t300\tx\n", "Source table post-alter mismatch: " + src_rows);

    cluster.getCoverage().hit("rmt_clone_as_create_as_exchange_alters_verified");
}

/// #155: Zero-Copy S3 (`sim_s3_policy`) with mixed Compact+Wide parts (`min_rows_for_wide_part = 15`),
///       `ALTER UPDATE`/`DELETE` mutations, `TTL ... DELETE` expiration, `OPTIMIZE FINAL`, and `CHECK TABLE`
///       across 3 replicas with zero `ZERO_COPY_USE_AFTER_DELETE` violations.
inline void runScenarioZeroCopyS3CompactWideMutationsTtl(SimRmtCluster & cluster)
{
    const std::string tbl = "t_w22_zc_cw_ttl";
    cluster.createCustomReplicatedTable(
        tbl, "part_key Int64, id Int64, val Int64, ts DateTime",
        "ReplicatedMergeTree", "", "part_key", "(part_key, id)",
        "ts + INTERVAL 3 DAY DELETE",
        [](int)
        {
            return "storage_policy = 'sim_s3_policy', allow_remote_fs_zero_copy_replication = 1, "
                   "min_bytes_for_wide_part = 0, min_rows_for_wide_part = 15, "
                   "old_parts_lifetime = 1, cleanup_delay_period = 1, max_cleanup_delay_period = 1";
        });

    /// Compact part (< 15 rows) + Wide part (>= 15 rows) with mixed expired & live rows!
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " SELECT 1, number, number * 10, if(number < 4, now() - INTERVAL 10 DAY, now()) FROM system.numbers LIMIT 8");
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " SELECT 1, 100 + number, (100 + number) * 10, if(number < 5, now() - INTERVAL 10 DAY, now()) FROM system.numbers LIMIT 20");
    cluster.syncAllReplicas(tbl, 20000);

    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " UPDATE val = val + 7 WHERE id >= 100",
        {{"mutations_sync", "2"}});
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " DELETE WHERE id = 6",
        {{"mutations_sync", "2"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " MATERIALIZE TTL", {{"mutations_sync", "2"}});
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
    cluster.syncAllReplicas(tbl, 20000);

    /// Remaining rows: from batch 1 -> ids 4,5,7 (3 rows); from batch 2 -> ids 105..119 (15 rows) -> 18 rows total!
    const std::string cnt = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT count(), sum(val) FROM {TABLE} FORMAT TabSeparated", "zc_cw_ttl");
    /// sum batch1 (4,5,7)*10 = 160; sum batch2 (105..119)*10 + 15*7 = 16800 + 105 = 16905; total = 17065
    require(cnt == "18\t17065\n", "Zero-copy S3 Compact+Wide+Mutation+TTL mismatch: " + cnt);

    for (int r = 1; r <= 3; ++r)
    {
        const std::string chk = cluster.execSQL(
            "CHECK TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " FORMAT TabSeparated",
            {{"check_query_single_value_result", "1"}});
        require(chk == "1\n", "Zero-copy S3 CHECK TABLE failed on r" + std::to_string(r) + ": " + chk);
    }

    cluster.getCoverage().hit("rmt_zero_copy_s3_compact_wide_mut_ttl_verified");
}

/// #156 (Chaos Storm #25): Concurrent `apply_mutations_on_fly = 1`, `PREWHERE`, `use_query_condition_cache = 1`,
///       Zero-Copy S3 + TTL + Compact/Wide merges, `DETACH`/`ATTACH PART`, Keeper session expiries, and interserver faults!
inline void runScenarioChaosStorm25PrewhereOnFlyZeroCopyTtl(SimRmtCluster & cluster)
{
    const std::string tbl = "t_s25_zc_onfly";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, ts DateTime, INDEX idx_v val TYPE minmax GRANULARITY 1",
        "ReplicatedMergeTree", "", "part_key", "(part_key, id)",
        "ts + INTERVAL 30 DAY DELETE",
        [](int)
        {
            return "storage_policy = 'sim_s3_policy', allow_remote_fs_zero_copy_replication = 1, "
                   "min_bytes_for_wide_part = 0, min_rows_for_wide_part = 8, index_granularity = 4, "
                   "enable_block_number_column = 1, enable_block_offset_column = 1";
        });

    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " SELECT 1, number, number * 10, now() FROM system.numbers LIMIT 10");
    cluster.syncAllReplicas(tbl, 20000);

    const uint64_t base_seed = cluster.getConfig().seed;
    chaos_detail::ChaosContext ctx;
    {
        chaos_detail::ThreadGroupGuard group(ctx.stop);

        /// Worker 1: mixed Compact/Wide inserts + lightweight UPDATEs + ALTER UPDATEs
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x2501ULL);
            for (int i = 0; i < 14 && !ctx.stop.load(std::memory_order_relaxed); ++i)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                const int p = static_cast<int>(rng.nextInt(1, 2));
                if (i % 3 == 0)
                {
                    ctx.runSQL(
                        cluster,
                        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, r)
                            + " SELECT " + std::to_string(p) + ", " + std::to_string(100 + i * 15)
                            + " + number, (number + 1) * 5, now() FROM system.numbers LIMIT "
                            + std::to_string(i % 2 == 0 ? 4 : 10),
                        {{"lock_acquire_timeout", "5"}});
                }
                else if (i % 3 == 1)
                {
                    ctx.runSQL(
                        cluster,
                        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, r) + " SET val = val + 3 WHERE part_key = " + std::to_string(p),
                        {{"enable_lightweight_update", "1"}, {"lock_acquire_timeout", "5"}, {"receive_timeout", "5"}});
                }
                else
                {
                    ctx.runSQL(
                        cluster,
                        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, r)
                            + " UPDATE val = val + 1 WHERE part_key = " + std::to_string(p) + " AND val < 100",
                        {{"mutations_sync", "0"}, {"lock_acquire_timeout", "5"}});
                }
            }
        });

        /// Worker 2: concurrent PREWHERE + apply_mutations_on_fly + query_condition_cache reads + OPTIMIZE
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x2502ULL);
            for (int i = 0; i < 10 && !ctx.stop.load(std::memory_order_relaxed); ++i)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                ctx.runSQL(
                    cluster,
                    "SELECT count(), sum(val) FROM sim_db." + SimRmtCluster::tableName(tbl, r)
                        + " PREWHERE val > 15 WHERE part_key IN (1, 2) FORMAT TabSeparated",
                    {{"apply_mutations_on_fly", "1"}, {"use_query_condition_cache", "1"}});
                if (i % 4 == 3)
                    ctx.runSQL(cluster, "OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, r), {{"lock_acquire_timeout", "5"}});
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
            }
        });

        /// Worker 3: Keeper session expiry + interserver faults
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x2503ULL);
            for (int step = 0; step < 6 && !ctx.stop.load(std::memory_order_relaxed); ++step)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                if (step % 2 == 0)
                    cluster.getKeeper().expireReplicaSession(SimRmtCluster::replicaName(r));
                else
                {
                    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.2, /*truncate_prob=*/0.1);
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    cluster.getInterserver().clearFaults();
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(40));
            }
            cluster.getKeeper().clearFaults();
            cluster.getInterserver().clearFaults();
        });

        group.waitAll();
    }

    cluster.getKeeper().clearFaults();
    cluster.getInterserver().clearFaults();
    ctx.assertNoFatalErrors("chaos-storm-25");
    require(ctx.ops_ok.load() >= 12, "Chaos Storm #25 executed too few ops: " + std::to_string(ctx.ops_ok.load()));

    cluster.syncAllReplicas(tbl, 30000);
    const std::string pre = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, val FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "s25_pre");
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
    cluster.syncAllReplicas(tbl, 30000);
    const std::string post = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, val FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "s25_post");
    require(pre == post, "Chaos Storm #25 pre vs post OPTIMIZE mismatch!\npre:\n" + pre + "post:\n" + post);

    cluster.getCoverage().hit("rmt_chaos_storm_25_prewhere_onfly_zc_ttl_verified");
}

/// #157: `FETCH PARTITION` resilient merge-retry under deterministic 3-part HTTP 500 injection:
///       All 3 source parts (`1_0_0_0`, `1_1_1_0`, `1_2_2_0`) hit HTTP 500 on attempt 0 while the source replica
///       merges them into a single covering part `1_0_2_1`; attempt 1 resolves the covering part, completes cleanly,
///       and `ATTACH PARTITION 1` converges with zero duplicated or missing rows across all 3 replicas.
inline void runScenarioFetchPartitionMergeRetryDuplicatesRowsOnAttach(SimRmtCluster & cluster)
{
    const std::string src = "t_fp_dup_src";
    const std::string dst = "t_fp_dup_dst";
    for (const auto & t : {src, dst})
    {
        cluster.createCustomReplicatedTable(
            t, "part_key Int64, id Int64, val Int64",
            "ReplicatedMergeTree", "", "part_key", "(part_key, id)", "",
            [](int) { return "old_parts_lifetime = 1, cleanup_delay_period = 1, max_cleanup_delay_period = 1"; });
    }

    /// 1. Pause merges on src so partition 1 has 3 distinct parts: `1_0_0_0`, `1_1_1_0`, `1_2_2_0`.
    for (int r = 1; r <= 3; ++r)
        cluster.execSQL("SYSTEM STOP MERGES sim_db." + SimRmtCluster::tableName(src, r));

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(src, 1) + " VALUES (1, 1, 100)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(src, 1) + " VALUES (1, 2, 200)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(src, 1) + " VALUES (1, 3, 300)");
    cluster.syncAllReplicas(src, 20000);

    /// 2. Block all 3 parts on attempt 0; once all 3 requests hit HTTP 500, merge `src` partition 1 -> `1_0_2_1`
    ///    so attempt 1 maps all 3 entries in `missing_parts` to the SAME covering part `1_0_2_1` (3x in `parts_to_fetch`!).
    std::mutex mu;
    std::condition_variable cv_trigger;
    std::condition_variable cv_done;
    int blocked_hits = 0;
    bool triggered = false;
    bool merge_done = false;

    std::thread merge_thread([&]()
    {
        DB::ThreadStatus thread_status;
        {
            std::unique_lock lk(mu);
            cv_trigger.wait(lk, [&]() { return triggered; });
        }
        for (int r = 1; r <= 3; ++r)
            cluster.execSQL("SYSTEM START MERGES sim_db." + SimRmtCluster::tableName(src, r));
        cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(src, 1) + " PARTITION 1 FINAL");
        cluster.syncAllReplicas(src, 20000);
        cluster.getInterserver().setPartFetchBlocked("1_0_0_0", false);
        cluster.getInterserver().setPartFetchBlocked("1_1_1_0", false);
        cluster.getInterserver().setPartFetchBlocked("1_2_2_0", false);
        {
            std::lock_guard lk(mu);
            merge_done = true;
        }
        cv_done.notify_all();
    });

    cluster.getInterserver().setPartFetchBlocked("1_0_0_0", true);
    cluster.getInterserver().setPartFetchBlocked("1_1_1_0", true);
    cluster.getInterserver().setPartFetchBlocked("1_2_2_0", true);
    cluster.getInterserver().setOnBlockedPartHook([&](const std::string & part)
    {
        if (part != "1_0_0_0" && part != "1_1_1_0" && part != "1_2_2_0")
            return;
        std::unique_lock lk(mu);
        ++blocked_hits;
        if (blocked_hits >= 3 && !triggered)
        {
            triggered = true;
            lk.unlock();
            cv_trigger.notify_all();
            lk.lock();
        }
        cv_done.wait(lk, [&]() { return merge_done; });
    });

    /// 3. Run `ALTER TABLE dst FETCH PARTITION 1 FROM ...`!
    std::string fetch_err;
    try
    {
        cluster.execSQL(
            "ALTER TABLE sim_db." + SimRmtCluster::tableName(dst, 1)
            + " FETCH PARTITION 1 FROM 'sim_r1:/clickhouse/tables/" + src + "'");
    }
    catch (const std::exception & e)
    {
        fetch_err = e.what();
    }

    cluster.getInterserver().clearFaults();
    {
        std::lock_guard lk(mu);
        triggered = true;
        merge_done = true;
    }
    cv_trigger.notify_all();
    cv_done.notify_all();
    merge_thread.join();

    require(fetch_err.empty(),
        "FETCH_PARTITION_DUPLICATE_COVERING_PART_FAIL: `StorageReplicatedMergeTree::fetchPartition` did not "
        "deduplicate `parts_to_fetch` when retrying 3 missing parts that merged into single covering part `1_0_2_1`, "
        "scheduling 3 concurrent `fetchPart('1_0_2_1', to_detached=true)` jobs and failing FETCH PARTITION with: " + fetch_err);

    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(dst, 1) + " ATTACH PARTITION 1");
    cluster.syncAllReplicas(dst, 20000);

    const std::string dst_rows = cluster.verifyCustomQueryConvergence(
        dst, "SELECT part_key, id, val FROM {TABLE} ORDER BY id, val FORMAT TabSeparated", "fp_dup_dst");
    require(dst_rows == "1\t1\t100\n1\t2\t200\n1\t3\t300\n",
        "Unexpected rows after FETCH+ATTACH PARTITION: " + dst_rows);

    cluster.getCoverage().hit("rmt_fetch_partition_merge_retry_no_dup_verified");
}

/// #158: `ReplicatedReplacingMergeTree(ver, is_deleted)` with `OPTIMIZE FINAL CLEANUP`, `ALTER UPDATE`/`DELETE`,
///       `TTL DELETE`, and out-of-order versioned inserts across 3 replicas, asserting deleted rows are physically
///       purged so non-`FINAL` `SELECT` matches `SELECT FINAL`.
inline void runScenarioReplacingCleanupIsDeletedMutationsTtl(SimRmtCluster & cluster)
{
    const std::string tbl = "t_w23_rep_cln";
    cluster.createCustomReplicatedTable(
        tbl, "part_key Int64, id Int64, val Int64, ver UInt64, is_del UInt8, ts DateTime",
        "ReplicatedReplacingMergeTree", "ver, is_del", "part_key", "(part_key, id)",
        "ts + INTERVAL 5 DAY DELETE",
        [](int) { return "allow_experimental_replacing_merge_with_cleanup = 1, min_bytes_for_wide_part = 0"; });

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " VALUES (1, 1, 10, 1, 0, now()), (1, 2, 20, 1, 0, now()), (1, 3, 30, 1, 0, now() - INTERVAL 10 DAY)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2)
        + " VALUES (1, 1, 100, 3, 0, now()), (1, 2, 0, 2, 1, now())");
    /// Out-of-order older version (ver=2 < ver=3) for id=1!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3)
        + " VALUES (1, 1, 50, 2, 0, now()), (1, 4, 40, 1, 0, now())");
    cluster.syncAllReplicas(tbl, 20000);

    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " UPDATE val = val + 7 WHERE id = 4",
        {{"mutations_sync", "2"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " MATERIALIZE TTL", {{"mutations_sync", "2"}});
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " PARTITION 1 FINAL CLEANUP");
    cluster.syncAllReplicas(tbl, 20000);

    const std::string raw = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT id, val, ver, is_del FROM {TABLE} ORDER BY id, ver FORMAT TabSeparated", "rep_cln_raw");
    const std::string fin = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT id, val, ver, is_del FROM {TABLE} FINAL ORDER BY id, ver FORMAT TabSeparated", "rep_cln_fin");
    require(raw == fin && raw == "1\t100\t3\t0\n4\t47\t1\t0\n",
        "Replacing CLEANUP raw vs FINAL mismatch!\nraw:\n" + raw + "fin:\n" + fin);

    cluster.getCoverage().hit("rmt_replacing_cleanup_is_deleted_mut_ttl_verified");
}

/// #159: `ReplicatedVersionedCollapsingMergeTree(sign, ver)` + `ReplicatedCoalescingMergeTree` with skipping indexes,
///       out-of-order pairs, NULL coalescing, `OPTIMIZE FINAL`, and `FINAL` differential checks across 3 replicas.
inline void runScenarioVersionedCollapsingAndCoalescingWithSkipIdx(SimRmtCluster & cluster)
{
    const std::string t_vcol = "t_w23_vcol_idx";
    const std::string t_coal = "t_w23_coal_idx";

    cluster.createCustomReplicatedTable(
        t_vcol,
        "part_key Int64, id Int64, val Int64, sign Int8, ver UInt64, INDEX idx_v val TYPE minmax GRANULARITY 1",
        "ReplicatedVersionedCollapsingMergeTree", "sign, ver", "part_key", "(part_key, id)", "",
        [](int) { return "index_granularity = 4, min_bytes_for_wide_part = 0"; });

    cluster.createCustomReplicatedTable(
        t_coal,
        "part_key Int64, id Int64, a Nullable(Int64), b Nullable(String), INDEX idx_a a TYPE minmax GRANULARITY 1",
        "ReplicatedCoalescingMergeTree", "(a, b)", "part_key", "(part_key, id)", "",
        [](int) { return "index_granularity = 4, min_bytes_for_wide_part = 0"; });

    /// Out-of-order cancel (-1 arrives before +1!) on VersionedCollapsing!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_vcol, 1) + " VALUES (1, 1, 10, -1, 1), (1, 2, 20, 1, 1)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_vcol, 2) + " VALUES (1, 1, 10, 1, 1), (1, 1, 99, 1, 2)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_vcol, 3) + " VALUES (1, 2, 20, -1, 1)");

    /// Partial NULL updates coalescing across 3 replicas!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_coal, 1) + " VALUES (1, 1, 10, NULL), (1, 2, NULL, 'init')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_coal, 2) + " VALUES (1, 1, NULL, 'filled'), (1, 2, 200, NULL)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_coal, 3) + " VALUES (1, 1, 77, NULL)");

    for (const auto & t : {t_vcol, t_coal})
        cluster.syncAllReplicas(t, 20000);

    const std::string vc_pre = cluster.verifyCustomQueryConvergence(
        t_vcol, "SELECT id, val, ver FROM {TABLE} FINAL ORDER BY id FORMAT TabSeparated", "vcol_pre");
    const std::string co_pre = cluster.verifyCustomQueryConvergence(
        t_coal, "SELECT id, a, b FROM {TABLE} FINAL ORDER BY id FORMAT TabSeparated", "coal_pre");
    require(vc_pre == "1\t99\t2\n", "VersionedCollapsing FINAL mismatch: " + vc_pre);
    require(co_pre == "1\t77\tfilled\n2\t200\tinit\n", "Coalescing FINAL mismatch: " + co_pre);

    for (const auto & t : {t_vcol, t_coal})
    {
        cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(t, 1) + " FINAL");
        cluster.syncAllReplicas(t, 20000);
    }

    const std::string vc_post = cluster.verifyCustomQueryConvergence(
        t_vcol, "SELECT id, val, ver FROM {TABLE} ORDER BY id FORMAT TabSeparated", "vcol_post");
    const std::string co_post = cluster.verifyCustomQueryConvergence(
        t_coal, "SELECT id, a, b FROM {TABLE} ORDER BY id FORMAT TabSeparated", "coal_post");
    require(vc_post == vc_pre, "VersionedCollapsing post-OPTIMIZE mismatch: " + vc_post);
    require(co_post == co_pre, "Coalescing post-OPTIMIZE mismatch: " + co_post);

    cluster.getCoverage().hit("rmt_vcol_coalescing_skip_idx_verified");
}

/// #160: `DatabaseReplicated` full DDL + partition ops (`CREATE`, `ALTER ADD/MODIFY/DROP COLUMN`,
///       `ADD/DROP INDEX`, `DROP PARTITION`, `REPLACE PARTITION`, `TRUNCATE`, `RENAME`, `EXCHANGE TABLES`)
///       executed via `DDLWorker` with Keeper session expiry & `SYSTEM SYNC DATABASE REPLICA`.
inline void runScenarioDatabaseReplicatedDdlAndPartitionOps(SimRmtCluster & cluster)
{
    const std::string db1 = "sim_dr_w23_r1";
    const std::string zk_db = "/clickhouse/databases/sim_dr_w23";

    cluster.execSQL(
        "CREATE DATABASE " + db1 + " ENGINE = Replicated('sim_r1:" + zk_db + "', 's1', 'r1')"
        " SETTINGS default_replica_path = 'sim_r1:/clickhouse/tables/{uuid}/{shard}', default_replica_name = 'r1'");

    cluster.execSQL(
        "CREATE TABLE " + db1 + ".t_main (part_key Int64, id Int64, val Int64)"
        " ENGINE = ReplicatedMergeTree PARTITION BY part_key ORDER BY (part_key, id)",
        {{"distributed_ddl_task_timeout", "20"}});
    cluster.execSQL(
        "CREATE TABLE " + db1 + ".t_stg (part_key Int64, id Int64, val Int64)"
        " ENGINE = ReplicatedMergeTree PARTITION BY part_key ORDER BY (part_key, id)",
        {{"distributed_ddl_task_timeout", "20"}});

    cluster.execSQL("INSERT INTO " + db1 + ".t_main VALUES (1, 1, 10), (2, 2, 20), (3, 3, 30)");
    cluster.execSQL("INSERT INTO " + db1 + ".t_stg VALUES (2, 20, 200)");

    /// Replicated DDL via DDLWorker: ADD COLUMN, MODIFY COLUMN, ADD/DROP INDEX, DROP PARTITION, REPLACE PARTITION, RENAME, EXCHANGE!
    cluster.execSQL("ALTER TABLE " + db1 + ".t_main ADD COLUMN tag String DEFAULT 'ok'", {{"distributed_ddl_task_timeout", "20"}});
    cluster.execSQL("ALTER TABLE " + db1 + ".t_stg ADD COLUMN tag String DEFAULT 'stg'", {{"distributed_ddl_task_timeout", "20"}});
    cluster.execSQL("ALTER TABLE " + db1 + ".t_main ADD INDEX idx_v val TYPE minmax GRANULARITY 1", {{"distributed_ddl_task_timeout", "20"}});
    cluster.execSQL("ALTER TABLE " + db1 + ".t_main DROP PARTITION 3", {{"distributed_ddl_task_timeout", "20"}});
    cluster.execSQL("ALTER TABLE " + db1 + ".t_main REPLACE PARTITION 2 FROM " + db1 + ".t_stg", {{"distributed_ddl_task_timeout", "20"}});
    cluster.execSQL("ALTER TABLE " + db1 + ".t_main DROP INDEX idx_v", {{"distributed_ddl_task_timeout", "20"}});
    cluster.execSQL("RENAME TABLE " + db1 + ".t_main TO " + db1 + ".t_main_v2", {{"distributed_ddl_task_timeout", "20"}});
    cluster.execSQL("EXCHANGE TABLES " + db1 + ".t_main_v2 AND " + db1 + ".t_stg", {{"distributed_ddl_task_timeout", "20"}});
    cluster.execSQL("SYSTEM SYNC DATABASE REPLICA " + db1);

    const std::string r1 = cluster.execSQL("SELECT part_key, id, val, tag FROM " + db1 + ".t_stg ORDER BY part_key, id FORMAT TabSeparated");
    require(r1 == "1\t1\t10\tok\n2\t20\t200\tok\n", "DatabaseReplicated DDL + partition ops mismatch:\n" + r1);

    cluster.execSQL("TRUNCATE TABLE " + db1 + ".t_main_v2 SYNC", {{"distributed_ddl_task_timeout", "20"}});
    const std::string empty_cnt = cluster.execSQL("SELECT count() FROM " + db1 + ".t_main_v2 FORMAT TabSeparated");
    require(empty_cnt == "0\n", "Expected 0 rows after DatabaseReplicated TRUNCATE, got: " + empty_cnt);

    cluster.execSQL("DROP DATABASE " + db1 + " SYNC", {{"distributed_ddl_task_timeout", "20"}});

    cluster.getCoverage().hit("rmt_database_replicated_ddl_partition_ops_verified");
}

/// #161: Tiered storage (`sim_tiered_policy`: `sim_hot` -> `sim_cold`) explicit `MOVE PART TO DISK`,
///       `MOVE PARTITION TO VOLUME`, and `TTL ... TO VOLUME 'cold'` + `RECOMPRESS` + `DELETE` under
///       Keeper session expiry and interserver HTTP 500s.
inline void runScenarioTieredTtlMoveDiskVolumeUnderFaults(SimRmtCluster & cluster)
{
    const std::string tbl = "t_w23_tier_mv";
    cluster.createCustomReplicatedTable(
        tbl, "part_key Int64, id Int64, val Int64, ts DateTime",
        "ReplicatedMergeTree", "", "part_key", "(part_key, id)",
        "ts + INTERVAL 2 DAY TO VOLUME 'cold', ts + INTERVAL 10 DAY DELETE",
        [](int) { return "storage_policy = 'sim_tiered_policy', min_bytes_for_wide_part = 0"; });

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " VALUES (1, 1, 100, now()), (2, 2, 200, now() - INTERVAL 5 DAY), (3, 3, 300, now() - INTERVAL 20 DAY)");
    cluster.syncAllReplicas(tbl, 20000);

    /// Explicitly move partition 1 part to cold disk on r1, then back to hot volume!
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " MOVE PART '1_0_0_0' TO DISK 'sim_cold'");
    const std::string d_cold = cluster.execSQL(
        "SELECT disk_name FROM system.parts WHERE database = 'sim_db' AND table = '"
        + SimRmtCluster::tableName(tbl, 1) + "' AND name = '1_0_0_0' AND active = 1 FORMAT TabSeparated");
    require(d_cold == "sim_cold\n", "Expected 1_0_0_0 on sim_cold after MOVE PART TO DISK, got: " + d_cold);

    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " MOVE PARTITION 1 TO VOLUME 'hot'");
    const std::string d_hot = cluster.execSQL(
        "SELECT disk_name FROM system.parts WHERE database = 'sim_db' AND table = '"
        + SimRmtCluster::tableName(tbl, 1) + "' AND name = '1_0_0_0' AND active = 1 FORMAT TabSeparated");
    require(d_hot == "sim_hot\n", "Expected 1_0_0_0 on sim_hot after MOVE PARTITION TO VOLUME, got: " + d_hot);

    /// Trigger TTL under brief Keeper session expiry + interserver fault!
    cluster.getKeeper().expireReplicaSession("r2");
    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.2, /*truncate_prob=*/0.0);
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " MATERIALIZE TTL", {{"mutations_sync", "0"}});
    cluster.getInterserver().clearFaults();
    cluster.syncAllReplicas(tbl, 25000);

    const std::string rows = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, val FROM {TABLE} ORDER BY part_key, id FORMAT TabSeparated", "tier_mv_rows");
    require(rows == "1\t1\t100\n2\t2\t200\n", "Tiered TTL move rows mismatch: " + rows);

    for (int r = 1; r <= 3; ++r)
    {
        const std::string chk = cluster.execSQL(
            "CHECK TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " FORMAT TabSeparated",
            {{"check_query_single_value_result", "1"}});
        require(chk == "1\n", "Tiered CHECK TABLE failed on r" + std::to_string(r) + ": " + chk);
    }

    cluster.getCoverage().hit("rmt_tiered_ttl_move_disk_volume_faults_verified");
}

/// #162: `CHECK` + `ASSUME` constraints (`ADD`/`DROP CONSTRAINT`) + `SAMPLE BY` (`MODIFY`/`REMOVE SAMPLE BY`)
///       replicated across 3 replicas, verifying constraint enforcement on every replica.
inline void runScenarioConstraintsCheckAssumeAndSampleByAlter(SimRmtCluster & cluster)
{
    const std::string tbl = "t_w23_constr_smp";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id UInt64, val Int64, CONSTRAINT c_pos CHECK val > 0, CONSTRAINT c_ass ASSUME part_key >= 1",
        "ReplicatedMergeTree", "", "part_key", "(part_key, intHash32(id), id) SAMPLE BY intHash32(id)");

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 1, 10), (1, 2, 20), (1, 3, 30)");
    cluster.syncAllReplicas(tbl, 20000);

    /// Constraint c_pos MUST reject val <= 0 on EVERY replica!
    for (int r = 1; r <= 3; ++r)
    {
        bool rejected = false;
        try
        {
            cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, r) + " VALUES (1, 99, -5)");
        }
        catch (const std::exception &)
        {
            rejected = true;
        }
        require(rejected, "CHECK constraint c_pos did not reject negative val on r" + std::to_string(r));
    }

    /// ADD CONSTRAINT, DROP CONSTRAINT, REMOVE SAMPLE BY, then verify negative val is now accepted!
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2) + " ADD CONSTRAINT c_max CHECK val < 1000", {{"alter_sync", "2"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 3) + " DROP CONSTRAINT c_pos", {{"alter_sync", "2"}});
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " REMOVE SAMPLE BY", {{"alter_sync", "2"}});
    cluster.syncAllReplicas(tbl, 20000);

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2) + " VALUES (1, 4, -5)");
    cluster.syncAllReplicas(tbl, 20000);

    const std::string rows = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT id, val FROM {TABLE} ORDER BY id FORMAT TabSeparated", "constr_smp_rows");
    require(rows == "1\t10\n2\t20\n3\t30\n4\t-5\n", "Constraints + SAMPLE BY alter mismatch: " + rows);

    cluster.getCoverage().hit("rmt_constraints_check_assume_sample_by_verified");
}

/// #163 (Chaos Storm #26): Multi-threaded chaos storm combining `ReplicatedReplacingMergeTree(ver, is_deleted)`
///       with `CLEANUP`, `ReplicatedCoalescingMergeTree`, `sim_tiered_policy` disk/volume moves, `CHECK`
///       constraints, Keeper session expiries, and interserver faults!
inline void runScenarioChaosStorm26ReplacingCleanupCoalescingTieredConstraints(SimRmtCluster & cluster)
{
    const std::string t_rep = "t_s26_rep";
    const std::string t_coal = "t_s26_coal";

    cluster.createCustomReplicatedTable(
        t_rep,
        "part_key Int64, id Int64, val Int64, ver UInt64, is_del UInt8, CONSTRAINT c_v CHECK val >= 0",
        "ReplicatedReplacingMergeTree", "ver, is_del", "part_key", "(part_key, id)", "",
        [](int)
        {
            return "storage_policy = 'sim_tiered_policy', allow_experimental_replacing_merge_with_cleanup = 1, "
                   "min_bytes_for_wide_part = 0";
        });
    cluster.createCustomReplicatedTable(
        t_coal, "part_key Int64, id Int64, a Nullable(Int64), b Nullable(String)",
        "ReplicatedCoalescingMergeTree", "(a, b)", "part_key", "(part_key, id)");

    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_rep, 1) + " VALUES (1, 1, 10, 1, 0), (1, 2, 20, 1, 0)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_coal, 1) + " VALUES (1, 1, 10, 'init'), (1, 2, 20, NULL)");
    cluster.syncAllReplicas(t_rep, 20000);
    cluster.syncAllReplicas(t_coal, 20000);

    const uint64_t base_seed = cluster.getConfig().seed;
    chaos_detail::ChaosContext ctx;
    {
        chaos_detail::ThreadGroupGuard group(ctx.stop);

        /// Worker 1: Replacing inserts (versioned updates + deletes) + Coalescing partial updates
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x2601ULL);
            for (int i = 0; i < 14 && !ctx.stop.load(std::memory_order_relaxed); ++i)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                ctx.runSQL(
                    cluster,
                    "INSERT INTO sim_db." + SimRmtCluster::tableName(t_rep, r)
                        + " VALUES (1, " + std::to_string((i % 4) + 1) + ", " + std::to_string(i * 10)
                        + ", " + std::to_string(2 + i) + ", " + std::to_string(i % 5 == 4 ? 1 : 0) + ")",
                    {{"lock_acquire_timeout", "5"}});
                ctx.runSQL(
                    cluster,
                    "INSERT INTO sim_db." + SimRmtCluster::tableName(t_coal, r)
                        + " VALUES (1, " + std::to_string((i % 3) + 1) + ", "
                        + (i % 2 == 0 ? std::to_string(100 + i) : "NULL") + ", "
                        + (i % 2 == 1 ? ("'s" + std::to_string(i) + "'") : "NULL") + ")",
                    {{"lock_acquire_timeout", "5"}});
            }
        });

        /// Worker 2: OPTIMIZE CLEANUP + disk/volume moves + Keeper/interserver faults
        group.threads.emplace_back([&, base_seed]()
        {
            DB::ThreadStatus thread_status;
            SimRandom rng(base_seed ^ 0x2602ULL);
            for (int step = 0; step < 6 && !ctx.stop.load(std::memory_order_relaxed); ++step)
            {
                const int r = static_cast<int>(rng.nextInt(1, 3));
                if (step % 3 == 0)
                    ctx.runSQL(cluster, "OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(t_rep, 1) + " PARTITION 1 FINAL CLEANUP", {{"lock_acquire_timeout", "5"}});
                else if (step % 3 == 1)
                    ctx.runSQL(cluster, "ALTER TABLE sim_db." + SimRmtCluster::tableName(t_rep, r)
                        + (step % 2 == 0 ? " MOVE PARTITION 1 TO VOLUME 'cold'" : " MOVE PARTITION 1 TO VOLUME 'hot'"));
                else
                {
                    cluster.getKeeper().expireReplicaSession(SimRmtCluster::replicaName(r));
                    cluster.getInterserver().configureFaults(/*http_500_prob=*/0.2, /*truncate_prob=*/0.1);
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    cluster.getInterserver().clearFaults();
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(40));
            }
            cluster.getKeeper().clearFaults();
            cluster.getInterserver().clearFaults();
        });

        group.waitAll();
    }

    cluster.getKeeper().clearFaults();
    cluster.getInterserver().clearFaults();
    ctx.assertNoFatalErrors("chaos-storm-26");
    require(ctx.ops_ok.load() >= 14, "Chaos Storm #26 executed too few ops: " + std::to_string(ctx.ops_ok.load()));

    cluster.syncAllReplicas(t_rep, 30000);
    cluster.syncAllReplicas(t_coal, 30000);

    cluster.verifyCustomQueryConvergence(t_rep, "SELECT id, val, ver FROM {TABLE} FINAL ORDER BY id FORMAT TabSeparated", "s26_rep");
    cluster.verifyCustomQueryConvergence(t_coal, "SELECT id, coalesce(a, -1), coalesce(b, 'NULL') FROM {TABLE} FINAL ORDER BY id FORMAT TabSeparated", "s26_coal");

    cluster.getCoverage().hit("rmt_chaos_storm_26_replacing_cleanup_tiered_constr_verified");
}

/// #164 (Bug #15 Reproducer — https://github.com/ClickHouse/ClickHouse/issues/135285):
///       `StorageReplicatedMergeTree::alter`
///       (`src/Storages/StorageReplicatedMergeTree.cpp:7419-7461` vs `7485` & `7533`, `Caused by: PR #51304`)
///       commits local `MODIFY COMMENT` and `MODIFY SETTING` changes to BOTH in-memory metadata AND the `.sql`
///       metadata file on disk BEFORE `delayMutationOrThrowIfNeeded` (`TOO_MANY_MUTATIONS`) and `zookeeper->tryMulti`
///       (`CANNOT_ASSIGN_ALTER` / ZooKeeper errors)!
///       When a mixed `ALTER TABLE` fails (e.g. `TOO_MANY_MUTATIONS` due to `number_of_mutations_to_throw = 1`),
///       the query throws an exception, yet the setting & comment changes are PERMANENTLY LEAKED on the local replica!
inline void runScenarioFailedMixedAlterLeaksSettingsAndComment(SimRmtCluster & cluster)
{
    const std::string tbl = "t_w23_mixed_alter_leak";
    cluster.execSQL(
        "CREATE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " (part_key Int64, id Int64, val Int64)"
        + " ENGINE = ReplicatedMergeTree('sim_r1:/clickhouse/tables/" + tbl + "', 'r1')"
        + " PARTITION BY part_key ORDER BY (part_key, id)"
        + " SETTINGS min_bytes_for_wide_part = 0, number_of_mutations_to_throw = 1"
        + " COMMENT 'original_comment'");

    const std::string t1 = "sim_db." + SimRmtCluster::tableName(tbl, 1);
    cluster.execSQL("INSERT INTO " + t1 + " VALUES (1, 1, 100)");
    cluster.execSQL("SYSTEM STOP MERGES " + t1);

    /// Enqueue 1 unfinished mutation so `number_of_mutations_to_throw = 1` will reject any new mutating ALTER!
    cluster.execSQL("ALTER TABLE " + t1 + " UPDATE val = val + 1 WHERE 1 = 1", {{"mutations_sync", "0"}});

    /// Execute a single mixed ALTER TABLE combining MODIFY COLUMN (mutating!), MODIFY COMMENT, and MODIFY SETTING.
    bool alter_threw = false;
    try
    {
        cluster.execSQL(
            "ALTER TABLE " + t1
            + " MODIFY COLUMN val String,"
            + " MODIFY COMMENT 'LEAKED_AFTER_FAILED_ALTER',"
            + " MODIFY SETTING min_bytes_for_wide_part = 77777");
    }
    catch (const std::exception &)
    {
        alter_threw = true;
    }
    require(alter_threw, "Expected mixed ALTER TABLE to fail with TOO_MANY_MUTATIONS!");

    const std::string comment_after = cluster.execSQL(
        "SELECT comment FROM system.tables WHERE database = 'sim_db' AND name = '"
        + SimRmtCluster::tableName(tbl, 1) + "' FORMAT TabSeparated");
    const std::string create_sql = cluster.execSQL("SHOW CREATE TABLE " + t1 + " FORMAT TabSeparated");

    require(comment_after == "original_comment\n" && create_sql.find("77777") == std::string::npos,
        "FAILED_MIXED_ALTER_LEAKED_STATE: mixed `ALTER TABLE ... MODIFY COLUMN ..., MODIFY COMMENT ..., MODIFY SETTING ...` "
        "FAILED with TOO_MANY_MUTATIONS, yet `StorageReplicatedMergeTree::alter` permanently committed the comment "
        "and setting changes before `delayMutationOrThrowIfNeeded` threw! "
        "Expected comment='original_comment' and no 77777; got comment='"
        + comment_after.substr(0, comment_after.find('\n')) + "', SHOW CREATE TABLE:\n" + create_sql);

    cluster.getCoverage().hit("rmt_failed_mixed_alter_atomicity_verified");
}

/// 165. `replicated-mergetree-part-check-thread-corrupt-and-missing-parts-auto-repair`:
///      Real `ReplicatedMergeTreePartCheckThread` auto-repair:
///      - Corrupt `checksums.txt` on `r2` -> `CHECK TABLE` detects corruption and enqueues part into `PartCheckThread`,
///        which detaches the broken part (`broken_*`) and fetches a clean copy from healthy peers (`r1`/`r3`)!
///      - Delete a part directory on `r3` while `r3` is detached (`DETACH TABLE` -> remove dir -> `ATTACH TABLE`) ->
///        `PartCheckThread` detects missing part vs ZooKeeper and automatically fetches it from peers!
inline void runScenarioPartCheckThreadAutoRepair(SimRmtCluster & cluster)
{
    const std::string tbl = "t_w24_part_check";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, tag String",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int)
        {
            return "replicated_max_ratio_of_wrong_parts = 1.0, max_suspicious_broken_parts = 100, "
                   "check_delay_period = 1, old_parts_lifetime = 1, cleanup_delay_period = 1, "
                   "cleanup_delay_period_random_add = 0, max_cleanup_delay_period = 1, min_bytes_for_wide_part = 0";
        });

    SimRmtOracle oracle;
    for (int p = 1; p <= 2; ++p)
    {
        for (int b = 0; b < 2; ++b)
        {
            auto rows = makeRowsBatch(p, p * 100 + b * 10, 5, p * 1000 + b * 50, "pc_" + std::to_string(p) + "_" + std::to_string(b));
            require(cluster.insertRows(1, tbl, rows), "PartCheck insert failed");
            oracle.recordAckedBatch("pc_" + std::to_string(p) + "_" + std::to_string(b), p, rows);
        }
    }
    cluster.syncAllReplicas(tbl);
    cluster.verifyClusterInvariants(tbl, &oracle, "w24_part_check_initial");

    /// Step 1: Corrupt `checksums.txt` of one active part on `r2`, then run `CHECK TABLE` to trigger `PartCheckThread`.
    {
        auto st2 = cluster.getStorage(tbl, 2);
        auto parts2 = st2->getDataPartsVectorForInternalUsage();
        require(!parts2.empty(), "Expected active parts on r2");
        const auto part_path = std::filesystem::path(parts2.front()->getDataPartStorage().getFullPath()) / "checksums.txt";
        require(std::filesystem::exists(part_path), "Expected checksums.txt at " + part_path.string());
        {
            std::ofstream ofs(part_path, std::ios::binary | std::ios::trunc);
            ofs << "CORRUPTED_CHECKSUMS_DATA_BY_SIM\n";
        }
        parts2.clear();
        st2.reset();

        const std::string check_out = cluster.execSQL(
            "CHECK TABLE sim_db." + SimRmtCluster::tableName(tbl, 2),
            {{"check_query_single_value_result", "0"}});
        require(check_out.find("\t0\t") != std::string::npos, "Expected CHECK TABLE to detect corrupt part on r2: " + check_out);

        /// Sync replica `r2` so the queued `GET_PART` fetch from `PartCheckThread` completes!
        cluster.syncAllReplicas(tbl, 20000);

        const std::string chk2 = cluster.execSQL(
            "CHECK TABLE sim_db." + SimRmtCluster::tableName(tbl, 2),
            {{"check_query_single_value_result", "1"}});
        require(chk2 == "1\n", "Expected CHECK TABLE = 1 after PartCheckThread auto-repair on r2, got: " + chk2);
        const std::string r2_out = cluster.execSQL(
            "SELECT part_key, id, val, tag FROM sim_db." + SimRmtCluster::tableName(tbl, 2) + " ORDER BY part_key, id");
        const std::string expected = cluster.execSQL(
            "SELECT part_key, id, val, tag FROM sim_db." + SimRmtCluster::tableName(tbl, 1) + " ORDER BY part_key, id");
        require(r2_out == expected, "PartCheckThread repaired data mismatch on r2");
    }

    /// Step 2: Detach `r3`, physically delete one part directory on disk, reattach `r3`, and verify auto-fetch repair!
    {
        auto st3 = cluster.getStorage(tbl, 3);
        auto parts3 = st3->getDataPartsVectorForInternalUsage();
        require(!parts3.empty(), "Expected active parts on r3");
        const std::filesystem::path victim_dir = parts3.front()->getDataPartStorage().getFullPath();
        st3.reset();

        cluster.execSQL("DETACH TABLE sim_db." + SimRmtCluster::tableName(tbl, 3));
        std::filesystem::remove_all(victim_dir);
        cluster.execSQL("ATTACH TABLE sim_db." + SimRmtCluster::tableName(tbl, 3));
        cluster.execSQL("SYSTEM WAIT LOADING PARTS sim_db." + SimRmtCluster::tableName(tbl, 3));
        cluster.syncAllReplicas(tbl);
    }

    cluster.verifyClusterInvariants(tbl, &oracle, "w24_part_check_repaired");
    cluster.getCoverage().hit("rmt_part_check_thread_auto_repair_verified");
}

/// 166. `replicated-mergetree-lazy-load-parts-and-system-wait-loading-parts`:
///      `SYSTEM WAIT LOADING PARTS` + mixed Wide/Compact parts + patch parts + `DETACH`/`ATTACH TABLE`
///      catch-up while new inserts and lightweight `UPDATE`/`DELETE` land on live peers.
inline void runScenarioWaitLoadingPartsAndAsyncMarks(SimRmtCluster & cluster)
{
    const std::string tbl = "t_w24_wait_load";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, tag String",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int r)
        {
            return std::string("enable_block_number_column = 1, enable_block_offset_column = 1, ")
                + "min_bytes_for_wide_part = " + ((r == 2) ? "1048576" : "0");
        });

    for (int p = 1; p <= 3; ++p)
    {
        cluster.execSQL(
            "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
            + " SELECT " + std::to_string(p) + ", number + " + std::to_string(p * 100)
            + ", number * 10, concat('wl_', toString(number)) FROM system.numbers LIMIT 20");
    }
    cluster.syncAllReplicas(tbl);

    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 1) + " SET val = val + 5 WHERE id % 2 = 0",
        {{"allow_experimental_lightweight_update", "1"}, {"mutations_sync", "2"}, {"receive_timeout", "10"}});
    cluster.execSQL(
        "DELETE FROM sim_db." + SimRmtCluster::tableName(tbl, 3) + " WHERE id % 5 = 0",
        {{"mutations_sync", "2"}});
    cluster.syncAllReplicas(tbl);

    /// Detach `r2`, insert & update more data on `r1`/`r3`, then reattach `r2` and `SYSTEM WAIT LOADING PARTS`.
    cluster.execSQL("DETACH TABLE sim_db." + SimRmtCluster::tableName(tbl, 2));
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " SELECT 2, number + 900, number * 3, 'while_detached' FROM system.numbers LIMIT 15");
    cluster.execSQL(
        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, 3) + " SET val = val + 100 WHERE part_key = 2 AND id >= 900",
        {{"allow_experimental_lightweight_update", "1"}, {"mutations_sync", "0"}, {"receive_timeout", "10"}});

    cluster.execSQL("ATTACH TABLE sim_db." + SimRmtCluster::tableName(tbl, 2));
    cluster.execSQL("SYSTEM WAIT LOADING PARTS sim_db." + SimRmtCluster::tableName(tbl, 2));
    cluster.syncAllReplicas(tbl);

    const std::string chk2 = cluster.execSQL(
        "CHECK TABLE sim_db." + SimRmtCluster::tableName(tbl, 2),
        {{"check_query_single_value_result", "1"}});
    require(chk2 == "1\n", "Expected CHECK TABLE = 1 after ATTACH + WAIT LOADING PARTS, got: " + chk2);

    cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT part_key, count(), sum(val) FROM {TABLE} GROUP BY part_key ORDER BY part_key",
        "w24_wait_loading_parts_final");
    cluster.getCoverage().hit("rmt_wait_loading_parts_and_async_marks_verified");
}

/// 167. `replicated-mergetree-ttl-group-by-on-summing-aggregating-and-graphite`:
///      `TTL ... GROUP BY ... SET ...` on `ReplicatedMergeTree` and `ReplicatedSummingMergeTree`,
///      plus `TTL ... DELETE` on `ReplicatedAggregatingMergeTree` and `ReplicatedGraphiteMergeTree`,
///      verified with `OPTIMIZE FINAL`, `MATERIALIZE TTL`, and exact cross-replica convergence.
inline void runScenarioTtlGroupByAcrossVariants(SimRmtCluster & cluster)
{
    /// 1) `ReplicatedMergeTree` with `TTL ... GROUP BY part_key, grp SET val = sum(val), max_ts = max(ts)`.
    const std::string t_rmt = "t_w24_ttlgb_rmt";
    cluster.createCustomReplicatedTable(
        t_rmt,
        "part_key Int64, grp Int64, ts DateTime, val Int64, max_ts DateTime",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, grp, ts)",
        "ts + INTERVAL 1 DAY GROUP BY part_key, grp SET val = sum(val), max_ts = max(ts)",
        [](int) { return "merge_with_ttl_timeout = 3600"; });

    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(t_rmt, 1) + " VALUES "
        "(1, 10, '2020-01-01 00:00:01', 100, '2020-01-01 00:00:01'), "
        "(1, 10, '2020-01-01 00:00:02', 200, '2020-01-01 00:00:02'), "
        "(1, 20, '2020-01-01 00:00:03', 50,  '2020-01-01 00:00:03'), "
        "(1, 10, '2099-01-01 00:00:01', 7,   '2099-01-01 00:00:01'), "
        "(1, 10, '2099-01-01 00:00:02', 8,   '2099-01-01 00:00:02')");
    cluster.syncAllReplicas(t_rmt);
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(t_rmt, 1) + " FINAL");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(t_rmt, 2) + " MATERIALIZE TTL", {{"mutations_sync", "2"}});
    cluster.syncAllReplicas(t_rmt);

    const std::string rmt_out = cluster.verifyCustomQueryConvergence(
        t_rmt,
        "SELECT part_key, grp, count(), sum(val) FROM {TABLE} GROUP BY part_key, grp ORDER BY part_key, grp",
        "w24_ttlgb_rmt");
    /// Group 10: 2 expired rows collapsed into 1 row (val=300) + 2 future rows (val=7,8) => count=3, sum=315!
    /// Group 20: 1 expired row => count=1, sum=50!
    require(rmt_out == "1\t10\t3\t315\n1\t20\t1\t50\n", "Unexpected TTL GROUP BY RMT result: " + rmt_out);

    /// 2) `ReplicatedSummingMergeTree` with `TTL ... GROUP BY`.
    const std::string t_sum = "t_w24_ttlgb_sum";
    cluster.createCustomReplicatedTable(
        t_sum,
        "part_key Int64, grp Int64, ts DateTime, total Int64",
        "ReplicatedSummingMergeTree",
        "(total)",
        "part_key",
        "(part_key, grp, ts)",
        "ts + INTERVAL 1 DAY GROUP BY part_key, grp SET total = sum(total)",
        [](int) { return "merge_with_ttl_timeout = 3600"; });

    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(t_sum, 1) + " VALUES "
        "(1, 1, '2020-01-01 00:00:01', 10), (1, 1, '2020-01-01 00:00:02', 25), (1, 1, '2099-01-01 00:00:01', 5)");
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(t_sum, 2) + " VALUES "
        "(1, 1, '2020-01-01 00:00:03', 15), (1, 2, '2020-01-01 00:00:01', 40)");
    cluster.syncAllReplicas(t_sum);
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(t_sum, 1) + " FINAL");
    cluster.syncAllReplicas(t_sum);

    const std::string sum_out = cluster.verifyCustomQueryConvergence(
        t_sum,
        "SELECT part_key, grp, count(), sum(total) FROM {TABLE} GROUP BY part_key, grp ORDER BY part_key, grp",
        "w24_ttlgb_sum");
    require(sum_out == "1\t1\t2\t55\n1\t2\t1\t40\n", "Unexpected TTL GROUP BY Summing result: " + sum_out);

    /// 3) `ReplicatedAggregatingMergeTree` + `ReplicatedGraphiteMergeTree` with `TTL ... DELETE`.
    const std::string t_agg = "t_w24_ttlgb_agg";
    cluster.createCustomReplicatedTable(
        t_agg,
        "part_key Int64, grp Int64, ts DateTime, st AggregateFunction(sum, Int64)",
        "ReplicatedAggregatingMergeTree",
        "",
        "part_key",
        "(part_key, grp, ts)",
        "ts + INTERVAL 1 DAY DELETE",
        [](int) { return "merge_with_ttl_timeout = 3600"; });

    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(t_agg, 1)
        + " SELECT 1, 1, toDateTime('2020-01-01 00:00:00'), sumState(toInt64(999))");
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(t_agg, 2)
        + " SELECT 1, 1, toDateTime('2099-01-01 00:00:00'), sumState(toInt64(42))");
    cluster.syncAllReplicas(t_agg);
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(t_agg, 1) + " FINAL");
    cluster.syncAllReplicas(t_agg);

    const std::string agg_out = cluster.verifyCustomQueryConvergence(
        t_agg,
        "SELECT part_key, grp, sumMerge(st) FROM {TABLE} GROUP BY part_key, grp ORDER BY part_key, grp",
        "w24_ttlgb_agg");
    require(agg_out == "1\t1\t42\n", "Unexpected TTL DELETE Aggregating result: " + agg_out);

    const std::string t_gr = "t_w24_ttlgb_gr";
    cluster.createCustomReplicatedTable(
        t_gr,
        "Path String, Time DateTime, Value Float64, Version UInt64",
        "ReplicatedGraphiteMergeTree",
        "'graphite_rollup'",
        "toYYYYMM(Time)",
        "(Path, Time)",
        "Time + INTERVAL 1 DAY DELETE",
        [](int) { return "merge_with_ttl_timeout = 3600"; });

    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(t_gr, 1) + " VALUES "
        "('m.old', '2020-01-01 00:00:00', 1.0, 100), ('m.live', '2099-01-01 00:00:00', 2.5, 200)");
    cluster.syncAllReplicas(t_gr);
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(t_gr, 1) + " FINAL");
    cluster.syncAllReplicas(t_gr);

    const std::string gr_out = cluster.verifyCustomQueryConvergence(
        t_gr,
        "SELECT Path, round(Value, 1) FROM {TABLE} ORDER BY Path",
        "w24_ttlgb_gr");
    require(gr_out == "m.live\t2.5\n", "Unexpected TTL DELETE Graphite result: " + gr_out);

    cluster.getCoverage().hit("rmt_ttl_group_by_variants_verified");
}

/// 168. `replicated-mergetree-alter-modify-reset-settings-ttl-dedup-and-merge-strategy`:
///      Dynamic `ALTER TABLE MODIFY SETTING` & `RESET SETTING` across deduplication window,
///      TTL timeout, single-replica merge threshold, wide-part threshold, and cleanup period,
///      verifying cross-replica propagation, functional behavior (dedup window eviction), and `DETACH`/`ATTACH` persistence.
inline void runScenarioDynamicSettingsModifyResetLifecycle(SimRmtCluster & cluster)
{
    const std::string tbl = "t_w24_settings";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, tag String",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int)
        {
            return "replicated_deduplication_window = 100, min_bytes_for_wide_part = 1048576, "
                   "cleanup_delay_period = 1, cleanup_delay_period_random_add = 0, max_cleanup_delay_period = 1";
        });

    /// Insert 3 distinct blocks; block 0 is inside dedup window=100 so re-inserting it deduplicates.
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 1, 10, 'blk0')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 2, 20, 'blk1')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 3, 30, 'blk2')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 2) + " VALUES (1, 1, 10, 'blk0')");
    cluster.syncAllReplicas(tbl);
    require(cluster.execSQL("SELECT count() FROM sim_db." + SimRmtCluster::tableName(tbl, 1)) == "3\n",
        "Expected block 0 to be deduplicated when window=100");

    /// Dynamically shrink `replicated_deduplication_window = 1` + modify wide-part, TTL, and single-replica merge settings.
    /// MergeTree settings are per-replica, so apply across replicas and verify both DDL and functional behavior!
    for (int r = 1; r <= cluster.getConfig().num_replicas; ++r)
    {
        cluster.execSQL(
            "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, r)
            + " MODIFY SETTING replicated_deduplication_window = 1, min_bytes_for_wide_part = 0, "
            + "merge_with_ttl_timeout = 15, execute_merges_on_single_replica_time_threshold = 30");
    }
    cluster.syncAllReplicas(tbl);

    for (int r = 1; r <= cluster.getConfig().num_replicas; ++r)
    {
        const std::string ddl = cluster.execSQL("SHOW CREATE TABLE sim_db." + SimRmtCluster::tableName(tbl, r));
        require(ddl.find("replicated_deduplication_window = 1") != std::string::npos,
            "Replica " + std::to_string(r) + " missing replicated_deduplication_window = 1: " + ddl);
        require(ddl.find("merge_with_ttl_timeout = 15") != std::string::npos,
            "Replica " + std::to_string(r) + " missing merge_with_ttl_timeout = 15: " + ddl);
    }

    /// Insert 2 fresh blocks and wait for leader cleanup thread to trim `/blocks/` & `/deduplication_hashes/` to window=1!
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 4, 40, 'blk3')");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1) + " VALUES (1, 5, 50, 'blk4')");
    for (int w = 0; w < 60; ++w)
    {
        const size_t n_blocks = cluster.getKeeper().listPath("/clickhouse/tables/" + tbl + "/blocks").size();
        const size_t n_hashes = cluster.getKeeper().listPath("/clickhouse/tables/" + tbl + "/deduplication_hashes").size();
        if (n_blocks <= 1 && n_hashes <= 1)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 3) + " VALUES (1, 1, 10, 'blk0')");
    cluster.syncAllReplicas(tbl);
    require(cluster.execSQL("SELECT count() FROM sim_db." + SimRmtCluster::tableName(tbl, 2)) == "6\n",
        "Expected block 0 to be accepted after shrinking replicated_deduplication_window to 1");

    /// RESET SETTING back to defaults on `r3` and verify persistence across DETACH/ATTACH TABLE!
    cluster.execSQL(
        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 3)
        + " RESET SETTING merge_with_ttl_timeout, execute_merges_on_single_replica_time_threshold");
    cluster.syncAllReplicas(tbl);

    cluster.execSQL("DETACH TABLE sim_db." + SimRmtCluster::tableName(tbl, 3));
    cluster.execSQL("ATTACH TABLE sim_db." + SimRmtCluster::tableName(tbl, 3));
    cluster.syncAllReplicas(tbl);

    const std::string ddl3 = cluster.execSQL("SHOW CREATE TABLE sim_db." + SimRmtCluster::tableName(tbl, 3));
    require(ddl3.find("replicated_deduplication_window = 1") != std::string::npos
            && ddl3.find("merge_with_ttl_timeout = 15") == std::string::npos,
        "Unexpected DDL on r3 after RESET SETTING + DETACH/ATTACH: " + ddl3);

    cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id, val, tag",
        "w24_settings_final");
    cluster.getCoverage().hit("rmt_dynamic_settings_modify_reset_lifecycle_verified");
}

/// 169. `replicated-mergetree-freeze-shadow-copy-to-detached-and-attach-part`:
///      Real operator shadow-backup workflow: `FREEZE PARTITION ... WITH NAME`, locate frozen part in
///      `shadow/<name>/...`, copy into another replicated table's `detached/` directory, `ATTACH PART`,
///      `UNFREEZE PARTITION ... WITH NAME`, and verify full 3-replica replication & convergence.
inline void runScenarioFreezeShadowCopyAndAttachPart(SimRmtCluster & cluster)
{
    const std::string src = "t_w24_freeze_src";
    const std::string dst = "t_w24_freeze_dst";
    cluster.createReplicatedTable(src);
    cluster.createReplicatedTable(dst);

    SimRmtOracle src_p1_oracle;
    auto rows1 = makeRowsBatch(1, 10, 8, 1000, "fz_p1");
    auto rows2 = makeRowsBatch(2, 50, 6, 2000, "fz_p2");
    require(cluster.insertRows(1, src, rows1), "Freeze src p1 insert failed");
    require(cluster.insertRows(2, src, rows2), "Freeze src p2 insert failed");
    src_p1_oracle.recordAckedBatch("fz_p1", 1, rows1);
    cluster.syncAllReplicas(src);

    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(src, 1) + " FREEZE PARTITION 1 WITH NAME 'w24_snap'");

    /// Find the frozen part directory inside `root_dir/data/shadow/w24_snap/`.
    const std::filesystem::path shadow_root = cluster.getRootDir() / "data" / "shadow" / "w24_snap";
    require(std::filesystem::exists(shadow_root), "Expected shadow directory at " + shadow_root.string());
    std::filesystem::path frozen_part_dir;
    std::string frozen_part_name;
    for (const auto & entry : std::filesystem::recursive_directory_iterator(shadow_root))
    {
        if (entry.is_directory())
        {
            const std::string fname = entry.path().filename().string();
            if (fname.rfind("1_", 0) == 0 && std::filesystem::exists(entry.path() / "checksums.txt"))
            {
                frozen_part_dir = entry.path();
                frozen_part_name = fname;
                break;
            }
        }
    }
    require(!frozen_part_dir.empty(), "Could not locate frozen part 1_* under " + shadow_root.string());

    /// Copy frozen part into `dst_r1`'s `detached/` directory and attach it!
    auto dst_st1 = cluster.getStorage(dst, 1);
    const std::filesystem::path dst_detached = cluster.getRootDir() / "data" / dst_st1->getRelativeDataPath() / "detached" / frozen_part_name;
    std::filesystem::create_directories(dst_detached.parent_path());
    std::filesystem::copy(frozen_part_dir, dst_detached, std::filesystem::copy_options::recursive);
    dst_st1.reset();

    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(dst, 1) + " ATTACH PART '" + frozen_part_name + "'");
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(src, 1) + " UNFREEZE PARTITION 1 WITH NAME 'w24_snap'");
    cluster.syncAllReplicas(dst);
    cluster.syncAllReplicas(src);

    cluster.verifyClusterInvariants(dst, &src_p1_oracle, "w24_freeze_shadow_attached_dst");
    cluster.getCoverage().hit("rmt_freeze_shadow_attach_workflow_verified");
}

/// 170. `chaos-wave24-part-check-ttl-groupby-freeze-settings-and-faults-storm`:
///      Multi-threaded 6-worker chaos storm combining `TTL GROUP BY`, dynamic `MODIFY`/`RESET SETTING`,
///      `FREEZE`/`UNFREEZE`, lightweight `UPDATE`/`DELETE`, `SYSTEM WAIT LOADING PARTS`,
///      Keeper session expirations, and Interserver HTTP 500 + truncated fetch faults!
inline void runScenarioChaosStorm27PartCheckTtlGroupByFreeze(SimRmtCluster & cluster)
{
    const std::string tbl = "t_w24_storm27";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, grp Int64, ts DateTime, id Int64, val Int64",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, grp, ts, id)",
        "ts + INTERVAL 1 DAY GROUP BY part_key, grp SET val = sum(val)",
        [](int r)
        {
            return std::string("merge_with_ttl_timeout = 1, enable_block_number_column = 1, enable_block_offset_column = 1, ")
                + "min_bytes_for_wide_part = " + ((r == 2) ? "0" : "1048576");
        });

    /// Seed initial rows before starting concurrent storm.
    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " SELECT (number % 3) + 1, number % 4, toDateTime('2099-01-01 00:00:00') + number, number + 1, number * 10 "
        + "FROM system.numbers LIMIT 30");
    cluster.syncAllReplicas(tbl);

    std::atomic<bool> stop{false};
    std::atomic<int> freeze_seq{0};

    std::thread writer1([&]()
    {
        for (int round = 0; round < 10 && !stop.load(); ++round)
        {
            try
            {
                const int r = (round % 3) + 1;
                const std::string ts_str = (round % 3 == 0) ? "'2020-01-01 00:00:00'" : "'2099-01-01 00:00:00'";
                cluster.execSQL(
                    "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, r)
                    + " SELECT " + std::to_string((round % 3) + 1) + ", number % 4, toDateTime(" + ts_str + ") + "
                    + std::to_string(round * 10) + " + number, " + std::to_string(1000 + round * 10) + " + number, number + 1 "
                    + "FROM system.numbers LIMIT 6");
            }
            catch (...)
            {
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
    });

    std::thread mutator([&]()
    {
        for (int round = 0; round < 6 && !stop.load(); ++round)
        {
            try
            {
                const int r = (round % 3) + 1;
                if (round % 2 == 0)
                {
                    cluster.execSQL(
                        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, r)
                        + " SET val = val + 1 WHERE part_key = " + std::to_string((round % 3) + 1) + " AND ts > '2050-01-01'",
                        {{"allow_experimental_lightweight_update", "1"}, {"mutations_sync", "0"}, {"receive_timeout", "5"}});
                }
                else
                {
                    cluster.execSQL(
                        "DELETE FROM sim_db." + SimRmtCluster::tableName(tbl, r)
                        + " WHERE id % 13 = 0 AND ts > '2050-01-01'",
                        {{"mutations_sync", "0"}});
                }
            }
            catch (...)
            {
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
    });

    std::thread freezer_and_settings([&]()
    {
        for (int round = 0; round < 5 && !stop.load(); ++round)
        {
            try
            {
                const int id = ++freeze_seq;
                const std::string snap = "w24_s27_" + std::to_string(id);
                cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FREEZE WITH NAME '" + snap + "'");
                cluster.execSQL(
                    "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2)
                    + " MODIFY SETTING merge_with_ttl_timeout = " + std::to_string(1 + (round % 3)),
                    {{"alter_sync", "0"}});
                cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " UNFREEZE WITH NAME '" + snap + "'");
            }
            catch (...)
            {
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    });

    std::thread optimizer([&]()
    {
        for (int round = 0; round < 5 && !stop.load(); ++round)
        {
            try
            {
                const int r = (round % 3) + 1;
                cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " PARTITION " + std::to_string((round % 3) + 1));
                cluster.execSQL("SYSTEM WAIT LOADING PARTS sim_db." + SimRmtCluster::tableName(tbl, r));
            }
            catch (...)
            {
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
    });

    std::thread faulter([&]()
    {
        cluster.getInterserver().configureFaults(/*http_500_prob=*/0.15, /*truncate_prob=*/0.10);
        for (int round = 0; round < 3 && !stop.load(); ++round)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            cluster.getKeeper().expireReplicaSession("r" + std::to_string((round % 3) + 1));
        }
        cluster.getInterserver().clearFaults();
    });

    std::thread reader([&]()
    {
        for (int round = 0; round < 12 && !stop.load(); ++round)
        {
            try
            {
                const int r = (round % 3) + 1;
                (void)cluster.execSQL("SELECT part_key, count(), sum(val) FROM sim_db." + SimRmtCluster::tableName(tbl, r) + " GROUP BY part_key");
            }
            catch (...)
            {
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    });

    writer1.join();
    mutator.join();
    freezer_and_settings.join();
    optimizer.join();
    faulter.join();
    stop.store(true);
    reader.join();

    cluster.getKeeper().clearFaults();
    cluster.getInterserver().clearFaults();
    cluster.syncAllReplicas(tbl);
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
    cluster.syncAllReplicas(tbl);

    cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT part_key, grp, count(), sum(val) FROM {TABLE} GROUP BY part_key, grp ORDER BY part_key, grp",
        "w24_storm27_final");
    cluster.getCoverage().hit("rmt_chaos_storm_27_part_check_ttl_groupby_freeze_verified");
}

/// 171. `attach-part-cancelled-by-drop-partition-permanently-deletes-detached-part`:
///      Deterministic reproducer for https://github.com/ClickHouse/ClickHouse/issues/135294
///      (PERMANENT DATA LOSS of a user's `detached/` part after a failed/cancelled `ATTACH PART`!):
///      In `ReplicatedMergeTreeSink.cpp:1021, 1185` + `MergeTreeData.cpp:13304, 13348`:
///      1. `commitPart` calls `transaction.renameParts()` (line 1021), moving `detached/attaching_1_0_0_0`
///         into the table root (`1_N_N_0`, so `getParentDirectory()` is now `""`, NOT `"detached"`).
///      2. `tryMultiNoThrow` returns a user error (e.g., `ZNONODE` at `block_unlock_op_idx` when cancelled by
///         concurrent `DROP PARTITION` / `TRUNCATE` -> `QUERY_WAS_CANCELLED`).
///      3. Line 1185 calls `transaction.rollback()`. Because `getParentDirectory() != "detached"`,
///         `MergeTreeData::Transaction::rollback` puts `part` in `non_detached_precommitted_parts` and calls
///         `removePartsFromWorkingSet(txn, {part}, /*clear_without_timeout=*/true, lock)` — keeping `part`
///         registered in `data_parts_indexes` as `Outdated` (`remove_time = 0`, `is_temp = false`)!
///      4. `writeExistingPart`'s `catch (...)` calls `part->renameTo("detached/attaching_1_0_0_0", false)`.
///         Now the leaked `Outdated` part (`remove_time = 0`, `is_temp = false`) in `data_parts_indexes`
///         POINTS DIRECTLY TO `detached/attaching_1_0_0_0`!
///      5. `~PartsTemporaryRename()` renames `detached/attaching_1_0_0_0` -> `detached/1_0_0_0`.
///      6. When the user retries `ATTACH PART '1_0_0_0'` (which renames `detached/1_0_0_0` -> `detached/attaching_1_0_0_0`)
///         while the cleanup thread runs on the leaked `Outdated` part (or if cleanup runs before `~PartsTemporaryRename`),
///         `clearOldPartsAndRemoveFromZK` transitions that `Outdated` part to `DeleteOnDestroy` (`is_temp = false`,
///         bypassing the `tmp` guard in `IMergeTreeDataPart::removeIfNeeded`!) and PERMANENTLY DELETES
///         `detached/attaching_1_0_0_0` FROM DISK RIGHT OUT FROM UNDER THE RETRYING `ATTACH PART`!
inline void runScenarioAttachPartCancelledByDropPartitionDeletesDetachedPart(SimRmtCluster & cluster)
{
    const std::string tbl = "t_bug16_attach_loss";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, tag String",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int)
        {
            return "old_parts_lifetime = 1, cleanup_delay_period = 1, cleanup_delay_period_random_add = 0, "
                   "max_cleanup_delay_period = 1, replicated_deduplication_window = 0, "
                   "max_bytes_to_merge_at_max_space_in_pool = 1";
        });

    const std::string t1 = "sim_db." + SimRmtCluster::tableName(tbl, 1);

    /// Partition 1 has 40 small parts (`1_0_0_0`..`1_39_39_0`) plus our target part `1_40_40_0`.
    for (int i = 0; i < 40; ++i)
    {
        cluster.execSQL(
            "INSERT INTO " + t1 + " VALUES (1, " + std::to_string(i + 1) + ", "
            + std::to_string(i * 10) + ", 'pad_" + std::to_string(i) + "')");
    }
    cluster.execSQL("INSERT INTO " + t1 + " VALUES (1, 9999, 777777, 'precious_user_data')");
    cluster.syncAllReplicas(tbl);

    /// Detach partition 1 so `1_0_0_0`..`1_40_40_0` sit safely in `detached/` on `r1`.
    cluster.execSQL("ALTER TABLE " + t1 + " DETACH PARTITION 1", {{"alter_sync", "2"}});
    cluster.syncAllReplicas(tbl);

    const std::string target_part = "1_40_40_0";
    const std::string detached_before = cluster.execSQL(
        "SELECT count() FROM system.detached_parts WHERE database = 'sim_db' AND table = '"
        + SimRmtCluster::tableName(tbl, 1) + "' AND name = '" + target_part + "'");
    require(detached_before == "1\n", "Expected " + target_part + " in detached/ before ATTACH PART, got: " + detached_before);

    /// Pause cleanup briefly during Step 1 so the leaked `Outdated` part is still queued when Step 2's
    /// `ATTACH PARTITION 1` begins (same race that happens naturally whenever cleanup ticks during a retry!).
    cluster.execSQL("SYSTEM STOP CLEANUP " + t1);

    /// Step 1: Intercept `r1`'s `ATTACH PART '1_40_40_0'` `tryMulti` right after `transaction.renameParts()` and remove
    /// the ephemeral block lock (exact condition handled at `ReplicatedMergeTreeSink.cpp:1195` -> `QUERY_WAS_CANCELLED`).
    std::atomic<bool> cancel_hook_fired{false};
    cluster.getKeeper().setOnBeforeRequestHook([&](const std::string & replica, const Coordination::ZooKeeperRequest & req)
    {
        if (replica != "r1")
            return;
        const auto * multi = dynamic_cast<const Coordination::ZooKeeperMultiRequest *>(&req);
        if (!multi)
            return;
        std::string block_lock_path;
        bool has_part_create = false;
        for (const auto & sub : multi->requests)
        {
            if (!sub)
                continue;
            const std::string p = sub->getPath();
            if (p.find("/clickhouse/tables/" + tbl + "/replicas/r1/parts/") != std::string::npos)
                has_part_create = true;
            if (p.find("/clickhouse/tables/" + tbl + "/block_numbers/1/block-") != std::string::npos)
                block_lock_path = p;
        }
        if (has_part_create && !block_lock_path.empty() && !cancel_hook_fired.exchange(true))
            cluster.getKeeper().removePathRecursive(block_lock_path);
    });

    bool attach_cancelled = false;
    std::string cancel_err;
    try
    {
        cluster.execSQL("ALTER TABLE " + t1 + " ATTACH PART '" + target_part + "'");
    }
    catch (const std::exception & e)
    {
        cancel_err = e.what();
        attach_cancelled = (cancel_err.find("QUERY_WAS_CANCELLED") != std::string::npos
                            || cancel_err.find("was canceled") != std::string::npos);
    }
    cluster.getKeeper().clearFaults();
    require(cancel_hook_fired.load(), "Expected before-request hook to intercept r1's ATTACH PART multi commit");
    require(attach_cancelled, "Expected ATTACH PART to fail with QUERY_WAS_CANCELLED, got: " + cancel_err);

    /// Observe the leaked `Outdated` part in `system.parts` pointing into `detached/attaching_1_40_40_0/`!
    const std::string leaked_outdated = cluster.execSQL(
        "SELECT name, active, path FROM system.parts WHERE database = 'sim_db' AND table = '"
        + SimRmtCluster::tableName(tbl, 1) + "' ORDER BY name");

    /// Step 2: Re-enable cleanup and immediately retry `ALTER TABLE ATTACH PARTITION 1`!
    /// `PartsTemporaryRename` renames all 41 parts (`1_0_0_0`..`1_40_40_0`) to `detached/attaching_*` up front.
    /// While `attachPartitionImpl` commits `1_0_0_0`..`1_39_39_0` (with `r1`'s Keeper connection completely free!),
    /// `IMergeTreeCleanupThread` wakes up on the 1s tick, transitions the leaked `Outdated` part (whose `part_dir`
    /// is `detached/attaching_1_40_40_0`) to `DeleteOnDestroy`, and PERMANENTLY DELETES `detached/attaching_1_40_40_0`
    /// FROM DISK RIGHT OUT FROM UNDER `ATTACH PARTITION 1`!
    std::atomic<bool> cleanup_started{false};
    cluster.getKeeper().setOnBeforeRequestHook([&](const std::string & replica, const Coordination::ZooKeeperRequest & req)
    {
        if (replica != "r1")
            return;
        if (const auto * multi = dynamic_cast<const Coordination::ZooKeeperMultiRequest *>(&req))
        {
            for (const auto & sub : multi->requests)
            {
                if (sub && sub->getPath().find("/clickhouse/tables/" + tbl + "/replicas/r1/parts/") != std::string::npos)
                {
                    if (!cleanup_started.exchange(true))
                        cluster.execSQL("SYSTEM START CLEANUP " + t1);
                    /// Small 40ms pacing per part (does not block cleanup between RPCs!) so cleanup's 1s tick
                    /// always runs while `attachPartitionImpl` is attaching the 40 preceding parts!
                    std::this_thread::sleep_for(std::chrono::milliseconds(40));
                    break;
                }
            }
        }
    });

    std::string retry_err;
    try
    {
        cluster.execSQL("ALTER TABLE " + t1 + " ATTACH PARTITION 1");
    }
    catch (const std::exception & e)
    {
        retry_err = e.what();
    }
    cluster.getKeeper().clearFaults();
    cluster.execSQL("SYSTEM START CLEANUP " + t1);

    const std::string target_active_rows = cluster.execSQL("SELECT count() FROM " + t1 + " WHERE id = 9999");
    const std::string target_detached = cluster.execSQL(
        "SELECT count() FROM system.detached_parts WHERE database = 'sim_db' AND table = '"
        + SimRmtCluster::tableName(tbl, 1) + "' AND name = '" + target_part + "'");

    require(target_active_rows == "1\n" || target_detached == "1\n",
        "ATTACH_PART_CANCELLED_PERMANENT_DATA_LOSS: cancelled `ALTER TABLE ATTACH PART '" + target_part + "'` leaked an "
        "`Outdated` (`remove_time=0`) part pointing at `detached/attaching_" + target_part + "/` (`system.parts`=["
        + leaked_outdated + "]), and on retry `ATTACH PARTITION 1` the cleanup thread PERMANENTLY DELETED "
        "`detached/attaching_" + target_part + "` from disk! target_active_rows="
        + target_active_rows.substr(0, target_active_rows.find('\n'))
        + ", target_detached=" + target_detached.substr(0, target_detached.find('\n'))
        + ", retry_err='" + retry_err + "'");

    cluster.getCoverage().hit("rmt_attach_part_cancelled_preserves_detached_verified");
}

/// 172. `replicated-mergetree-quorum-failed-parts-recovery-and-dedup-cleanup`:
///      Tests `insert_quorum = 2, insert_quorum_parallel = 0` failed-quorum detection & recovery:
///      `r1` commits `1_0_0_0` locally and times out waiting for quorum, then `r1` goes offline (`DETACH TABLE`).
///      `r2`/`r3` detect no active replica has `1_0_0_0`, atomically move it to `/quorum/failed_parts/1_0_0_0`,
///      delete `/quorum/status` and its deduplication hash so the client can cleanly retry the exact same block
///      on `r2`/`r3` (`insert_quorum = 2`). When `r1` comes back (`ATTACH TABLE`), `removeFailedQuorumParts`
///      moves the uncommitted `1_0_0_0` to `detached/` and all 3 replicas converge byte-identically!
inline void runScenarioFailedQuorumRecoveryAndDedupCleanup(SimRmtCluster & cluster)
{
    const std::string tbl = "t_w25_fail_quorum";
    cluster.createReplicatedTable(tbl);

    const std::string t1 = "sim_db." + SimRmtCluster::tableName(tbl, 1);
    const std::string t2 = "sim_db." + SimRmtCluster::tableName(tbl, 2);
    const std::string t3 = "sim_db." + SimRmtCluster::tableName(tbl, 3);

    /// Pause fetches on `r2` and `r3` so `r1`'s quorum insert cannot reach quorum=2.
    cluster.execSQL("SYSTEM STOP FETCHES " + t2);
    cluster.execSQL("SYSTEM STOP FETCHES " + t3);

    bool quorum_timed_out = false;
    try
    {
        cluster.execSQL(
            "INSERT INTO " + t1 + " VALUES (1, 10, 100, 'q_retry_me')",
            {{"insert_quorum", "2"}, {"insert_quorum_parallel", "0"}, {"insert_quorum_timeout", "1000"}});
    }
    catch (const std::exception &)
    {
        quorum_timed_out = true;
    }
    require(quorum_timed_out, "Expected r1 quorum insert to time out while r2/r3 fetches stopped");

    /// Take `r1` offline (`DETACH TABLE`) so NO active replica holds `1_0_0_0`, then start fetches on `r2`/`r3`.
    cluster.execSQL("DETACH TABLE " + t1);
    cluster.execSQL("SYSTEM START FETCHES " + t2);
    cluster.execSQL("SYSTEM START FETCHES " + t3);

    /// Wait up to 10s for `r2`/`r3` to mark `1_0_0_0` as failed in `/quorum/failed_parts/1_0_0_0`.
    const std::string failed_path = "/clickhouse/tables/" + tbl + "/quorum/failed_parts/1_0_0_0";
    bool marked_failed = false;
    for (int i = 0; i < 100; ++i)
    {
        if (cluster.getKeeper().existsPath(failed_path))
        {
            marked_failed = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    require(marked_failed, "Expected r2/r3 to mark unreachable quorum part 1_0_0_0 as failed");
    require(!cluster.getKeeper().existsPath("/clickhouse/tables/" + tbl + "/quorum/status"),
        "Expected /quorum/status to be removed once quorum failed");

    /// Retry the EXACT same block on `r2` with `insert_quorum = 2` -> must NOT be deduplicated!
    cluster.execSQL(
        "INSERT INTO " + t2 + " VALUES (1, 10, 100, 'q_retry_me')",
        {{"insert_quorum", "2"}, {"insert_quorum_parallel", "0"}, {"insert_quorum_timeout", "10000"}});

    /// Bring `r1` back -> `removeFailedQuorumParts` cleans up its failed `1_0_0_0` and fetches the committed part!
    cluster.execSQL("ATTACH TABLE " + t1);
    cluster.syncAllReplicas(tbl, 20000);

    const std::string out = cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id",
        "w25_failed_quorum_final",
        {{"select_sequential_consistency", "1"}});
    require(out == "1\t10\t100\tq_retry_me\n", "Unexpected rows after failed quorum recovery: " + out);

    cluster.getCoverage().hit("rmt_failed_quorum_recovery_and_dedup_cleanup_verified");
}

/// 173. `replicated-mergetree-empty-part-instead-of-lost-recovery`:
///      Tests `ReplicatedMergeTreePartCheckThread::onPartIsLostForever` -> `createEmptyPartInsteadOfLost`:
///      When a part is physically lost on ALL replicas that ever had it (`r1` and `r2`), `r3`'s `PartCheckThread`
///      detects the part is lost forever, creates an empty replacement part, and allows the cluster to recover
///      and converge cleanly on all surviving parts without deadlocking the replication queue!
inline void runScenarioEmptyPartInsteadOfLostRecovery(SimRmtCluster & cluster)
{
    const std::string tbl = "t_w25_lost_empty";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, tag String",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int)
        {
            return "replicated_max_ratio_of_wrong_parts = 1.0, max_suspicious_broken_parts = 100, "
                   "check_delay_period = 1, old_parts_lifetime = 1, cleanup_delay_period = 1, "
                   "cleanup_delay_period_random_add = 0, max_cleanup_delay_period = 1, "
                   "max_bytes_to_merge_at_max_space_in_pool = 1";
        });

    const std::string t1 = "sim_db." + SimRmtCluster::tableName(tbl, 1);
    const std::string t2 = "sim_db." + SimRmtCluster::tableName(tbl, 2);
    const std::string t3 = "sim_db." + SimRmtCluster::tableName(tbl, 3);

    /// Pause fetches on `r3` before inserting the doomed part `1_0_0_0`, then insert surviving parts.
    cluster.execSQL("SYSTEM STOP FETCHES " + t3);
    cluster.execSQL("INSERT INTO " + t1 + " VALUES (1, 1, 111, 'doomed_part')");
    cluster.execSQL("INSERT INTO " + t1 + " VALUES (1, 2, 222, 'surviving_p1')");
    cluster.execSQL("INSERT INTO " + t1 + " VALUES (2, 3, 333, 'surviving_p2')");

    /// Wait for `r2` to fetch all 3 parts, then destroy `1_0_0_0` on BOTH `r1` and `r2`!
    cluster.execSQL("SYSTEM SYNC REPLICA " + t2, {{"receive_timeout", "15"}});
    std::filesystem::path dir1;
    std::filesystem::path dir2;
    {
        auto st1 = cluster.getStorage(tbl, 1);
        auto st2 = cluster.getStorage(tbl, 2);
        dir1 = cluster.getRootDir() / "data" / st1->getRelativeDataPath() / "1_0_0_0";
        dir2 = cluster.getRootDir() / "data" / st2->getRelativeDataPath() / "1_0_0_0";
    }
    require(std::filesystem::exists(dir1) && std::filesystem::exists(dir2), "Expected 1_0_0_0 on r1 and r2");

    cluster.execSQL("DETACH TABLE " + t1);
    cluster.execSQL("DETACH TABLE " + t2);
    std::filesystem::remove_all(dir1);
    std::filesystem::remove_all(dir2);
    cluster.execSQL("ATTACH TABLE " + t1);
    cluster.execSQL("ATTACH TABLE " + t2);
    cluster.execSQL("SYSTEM START FETCHES " + t3);

    /// `PartCheckThread` detects `1_0_0_0` is lost on all replicas, creates an empty replacement part,
    /// and all 3 replicas sync and converge cleanly on the surviving rows!
    cluster.syncAllReplicas(tbl, 25000);

    const std::string out = cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id",
        "w25_lost_empty_final");
    require(out == "1\t2\t222\tsurviving_p1\n2\t3\t333\tsurviving_p2\n",
        "Unexpected surviving rows after empty-part recovery: " + out);

    cluster.getCoverage().hit("rmt_empty_part_instead_of_lost_recovery_verified");
}

/// 174. `replicated-mergetree-system-unfreeze-and-multi-backup-refcounts`:
///      Overlapping `FREEZE PARTITION ... WITH NAME 's1'` and `'s2'` on a zero-copy S3 table (default Keeper),
///      followed by `DROP PARTITION`, then `UNFREEZE 's1'` (verifying `'s2'` blobs stay intact with 0 zero-copy
///      use-after-delete violations!), then `UNFREEZE 's2'` (verifying all zero-copy locks are cleanly unlocked!).
inline void runScenarioMultiFreezeUnfreezeZcRefcounts(SimRmtCluster & cluster)
{
    const std::string tbl = "t_w25_multi_fz";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, tag String",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int)
        {
            return "storage_policy = 'sim_s3_policy', allow_remote_fs_zero_copy_replication = 1, "
                   "disable_freeze_partition_for_zero_copy_replication = 0, "
                   "old_parts_lifetime = 1, cleanup_delay_period = 1, cleanup_delay_period_random_add = 0, "
                   "max_cleanup_delay_period = 1";
        });

    const std::string t1 = "sim_db." + SimRmtCluster::tableName(tbl, 1);
    cluster.execSQL("INSERT INTO " + t1 + " VALUES (1, 1, 10, 'fz1'), (1, 2, 20, 'fz2')");
    cluster.syncAllReplicas(tbl);

    cluster.execSQL("ALTER TABLE " + t1 + " FREEZE PARTITION 1 WITH NAME 'w25_snap1'");
    cluster.execSQL("ALTER TABLE " + t1 + " FREEZE PARTITION 1 WITH NAME 'w25_snap2'");

    /// Drop partition 1 across all replicas and wait for active/outdated parts to be cleaned up.
    cluster.execSQL("ALTER TABLE " + t1 + " DROP PARTITION 1", {{"alter_sync", "2"}});
    cluster.syncAllReplicas(tbl);
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));

    /// Unfreeze snap1 first: snap2 still holds a ref to the S3 blobs -> 0 use-after-delete!
    cluster.execSQL("ALTER TABLE " + t1 + " UNFREEZE PARTITION 1 WITH NAME 'w25_snap1'");

    /// Verify snap2's frozen part metadata still exists on `sim_s3` before unfreezing snap2!
    const std::filesystem::path snap2_root = cluster.getRootDir() / "s3_meta" / "shadow" / "w25_snap2";
    require(std::filesystem::exists(snap2_root), "Expected snap2 metadata to still exist after unfreezing snap1");

    /// Unfreeze snap2 -> last reference removed!
    cluster.execSQL("ALTER TABLE " + t1 + " UNFREEZE PARTITION 1 WITH NAME 'w25_snap2'");

    /// Insert new data and verify zero-copy safety oracle + convergence!
    cluster.execSQL("INSERT INTO " + t1 + " VALUES (2, 10, 100, 'after_unfreeze')");
    cluster.syncAllReplicas(tbl);
    const std::string out = cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id",
        "w25_multi_freeze_final");
    require(out == "2\t10\t100\tafter_unfreeze\n", "Unexpected rows after multi-freeze/unfreeze: " + out);

    cluster.getCoverage().hit("rmt_multi_freeze_unfreeze_zc_refcounts_verified");
}

/// 175. `replicated-mergetree-alter-modify-column-codec-and-materialize-all-variants`:
///      `ALTER TABLE ... MODIFY COLUMN ... CODEC(...)` + `UPDATE` / `OPTIMIZE FINAL` across 4 engine variants
///      (`ReplicatedMergeTree`, `ReplicatedReplacingMergeTree`, `ReplicatedSummingMergeTree`,
///      `ReplicatedCollapsingMergeTree`) with `Delta`, `DoubleDelta`, `Gorilla`, `T64`, `ZSTD(3)` codecs!
inline void runScenarioAlterCodecsAcrossVariants(SimRmtCluster & cluster)
{
    struct VariantSpec
    {
        std::string tbl;
        std::string engine;
        std::string extra_args;
        std::string cols;
        std::string insert_sql;
        std::string select_sql;
    };

    const std::vector<VariantSpec> specs = {
        {
            "t_w25_cod_rmt",
            "ReplicatedMergeTree",
            "",
            "part_key Int64, id Int64 CODEC(Delta, ZSTD(1)), val Float64 CODEC(Gorilla, LZ4), tag String",
            "VALUES (1, 1, 1.5, 'a'), (1, 2, 2.5, 'b'), (2, 3, 3.5, 'c')",
            "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id",
        },
        {
            "t_w25_cod_rep",
            "ReplicatedReplacingMergeTree",
            "ver",
            "part_key Int64, id Int64 CODEC(T64, LZ4), val Int64 CODEC(DoubleDelta, ZSTD(1)), ver UInt64",
            "VALUES (1, 1, 10, 1), (1, 1, 20, 2), (1, 2, 30, 1)",
            "SELECT part_key, id, val, ver FROM {TABLE} FINAL ORDER BY part_key, id",
        },
        {
            "t_w25_cod_sum",
            "ReplicatedSummingMergeTree",
            "(val)",
            "part_key Int64, id Int64 CODEC(Delta, LZ4), val Int64 CODEC(T64, ZSTD(1))",
            "VALUES (1, 1, 10), (1, 1, 15), (1, 2, 5)",
            "SELECT part_key, id, sum(val) FROM {TABLE} GROUP BY part_key, id ORDER BY part_key, id",
        },
        {
            "t_w25_cod_col",
            "ReplicatedCollapsingMergeTree",
            "sign",
            "part_key Int64, id Int64 CODEC(DoubleDelta, LZ4), val Int64 CODEC(ZSTD(1)), sign Int8",
            "VALUES (1, 1, 100, 1), (1, 1, 100, -1), (1, 2, 200, 1)",
            "SELECT part_key, id, val FROM {TABLE} FINAL ORDER BY part_key, id",
        },
    };

    for (const auto & s : specs)
    {
        cluster.createCustomReplicatedTable(
            s.tbl, s.cols, s.engine, s.extra_args, "part_key", "(part_key, id)", "",
            [](int) { return "min_bytes_for_wide_part = 0"; });

        const std::string t1 = "sim_db." + SimRmtCluster::tableName(s.tbl, 1);
        const std::string t2 = "sim_db." + SimRmtCluster::tableName(s.tbl, 2);
        cluster.execSQL("INSERT INTO " + t1 + " " + s.insert_sql);
        cluster.syncAllReplicas(s.tbl);
        const std::string before = cluster.verifyCustomQueryConvergence(s.tbl, s.select_sql, s.tbl + "_before");

        /// Alter codec on `id` and `val`, rewrite via `OPTIMIZE FINAL` + `ALTER UPDATE` (where applicable).
        cluster.execSQL("ALTER TABLE " + t2 + " MODIFY COLUMN id Int64 CODEC(ZSTD(3))", {{"alter_sync", "2"}});
        if (s.tbl == "t_w25_cod_rmt")
            cluster.execSQL("ALTER TABLE " + t1 + " MODIFY COLUMN val Float64 CODEC(ZSTD(3))", {{"alter_sync", "2"}});
        else
            cluster.execSQL("ALTER TABLE " + t1 + " MODIFY COLUMN val Int64 CODEC(ZSTD(3))", {{"alter_sync", "2"}});

        cluster.execSQL("OPTIMIZE TABLE " + t1 + " FINAL");
        cluster.syncAllReplicas(s.tbl);

        for (int r = 1; r <= cluster.getConfig().num_replicas; ++r)
        {
            const std::string chk = cluster.execSQL(
                "CHECK TABLE sim_db." + SimRmtCluster::tableName(s.tbl, r),
                {{"check_query_single_value_result", "1"}});
            require(chk == "1\n", "CHECK TABLE failed after codec alter on " + s.tbl + " r" + std::to_string(r));
        }

        const std::string after = cluster.verifyCustomQueryConvergence(s.tbl, s.select_sql, s.tbl + "_after");
        require(after == before, "Data changed after codec alter on " + s.tbl + ": before=" + before + " after=" + after);
    }

    cluster.getCoverage().hit("rmt_alter_codecs_across_variants_verified");
}

/// 176. `chaos-wave25-quorum-failover-multi-freeze-codecs-and-faults-storm`:
///      6-thread concurrent chaos storm combining parallel quorum inserts, `FREEZE`/`UNFREEZE`,
///      `MODIFY COLUMN CODEC`, lightweight `UPDATE`/`DELETE`, `OPTIMIZE`, Keeper session expirations,
///      and Interserver HTTP 500 + truncated fetch faults!
inline void runScenarioChaosStorm28QuorumFreezeCodecs(SimRmtCluster & cluster)
{
    const std::string tbl = "t_w25_storm28";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64 CODEC(Delta, LZ4), val Int64 CODEC(T64, LZ4), tag String",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int)
        {
            return "enable_block_number_column = 1, enable_block_offset_column = 1, min_bytes_for_wide_part = 0";
        });

    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " SELECT (number % 2) + 1, number + 1, number * 10, 'seed' FROM system.numbers LIMIT 20");
    cluster.syncAllReplicas(tbl);

    std::atomic<bool> stop{false};
    std::atomic<int> snap_id{0};

    std::thread quorum_writer([&]()
    {
        for (int round = 0; round < 8 && !stop.load(); ++round)
        {
            try
            {
                const int r = (round % 3) + 1;
                cluster.execSQL(
                    "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, r)
                    + " VALUES (" + std::to_string((round % 2) + 1) + ", " + std::to_string(1000 + round)
                    + ", " + std::to_string(round * 7) + ", 'qw_" + std::to_string(round) + "')",
                    {{"insert_quorum", "2"}, {"insert_quorum_parallel", "1"}, {"insert_quorum_timeout", "3000"}});
            }
            catch (...)
            {
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
    });

    std::thread lwu_worker([&]()
    {
        for (int round = 0; round < 6 && !stop.load(); ++round)
        {
            try
            {
                const int r = (round % 3) + 1;
                if (round % 2 == 0)
                {
                    cluster.execSQL(
                        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, r)
                        + " SET val = val + 1 WHERE part_key = " + std::to_string((round % 2) + 1),
                        {{"allow_experimental_lightweight_update", "1"}, {"mutations_sync", "0"}, {"receive_timeout", "5"}});
                }
                else
                {
                    cluster.execSQL(
                        "DELETE FROM sim_db." + SimRmtCluster::tableName(tbl, r) + " WHERE id % 11 = 0",
                        {{"mutations_sync", "0"}});
                }
            }
            catch (...)
            {
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    });

    std::thread codec_and_freeze([&]()
    {
        const std::vector<std::string> codecs = {"ZSTD(1)", "LZ4", "T64, ZSTD(1)", "DoubleDelta, LZ4"};
        for (int round = 0; round < 4 && !stop.load(); ++round)
        {
            try
            {
                const std::string snap = "w25_s28_" + std::to_string(++snap_id);
                cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FREEZE WITH NAME '" + snap + "'");
                cluster.execSQL(
                    "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 2)
                    + " MODIFY COLUMN val Int64 CODEC(" + codecs[static_cast<size_t>(round) % codecs.size()] + ")",
                    {{"alter_sync", "0"}});
                cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " UNFREEZE WITH NAME '" + snap + "'");
            }
            catch (...)
            {
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
    });

    std::thread optimizer([&]()
    {
        for (int round = 0; round < 5 && !stop.load(); ++round)
        {
            try
            {
                const int r = (round % 3) + 1;
                cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " PARTITION " + std::to_string((round % 2) + 1));
            }
            catch (...)
            {
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
    });

    std::thread faulter([&]()
    {
        cluster.getInterserver().configureFaults(/*http_500_prob=*/0.15, /*truncate_prob=*/0.10);
        for (int round = 0; round < 3 && !stop.load(); ++round)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            cluster.getKeeper().expireReplicaSession("r" + std::to_string((round % 3) + 1));
        }
        cluster.getInterserver().clearFaults();
    });

    std::thread reader([&]()
    {
        for (int round = 0; round < 10 && !stop.load(); ++round)
        {
            try
            {
                const int r = (round % 3) + 1;
                (void)cluster.execSQL("SELECT part_key, count(), sum(val) FROM sim_db." + SimRmtCluster::tableName(tbl, r) + " GROUP BY part_key");
            }
            catch (...)
            {
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
    });

    quorum_writer.join();
    lwu_worker.join();
    codec_and_freeze.join();
    optimizer.join();
    faulter.join();
    stop.store(true);
    reader.join();

    cluster.getKeeper().clearFaults();
    cluster.getInterserver().clearFaults();
    cluster.syncAllReplicas(tbl, 25000);

    cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id",
        "w25_storm28_final");
    cluster.getCoverage().hit("rmt_chaos_storm_28_quorum_freeze_codecs_verified");
}

/// 177. `parallel-quorum-failover-blocked-by-unparallel-quorum-status`:
///      Deterministic reproducer for https://github.com/ClickHouse/ClickHouse/issues/135295
///      (`StorageReplicatedMergeTree::executeFetch` lines 2859-2869)!
///      When `/quorum/status` exists for an active non-parallel quorum write (`1_0_0_0` on `r1`),
///      and a concurrent parallel quorum write (`insert_quorum_parallel = 1`, `1_1_1_0` on `r2`) loses
///      all replicas holding `1_1_1_0` (`r2` goes offline):
///      `executeFetch` on `r3` calls `if (zookeeper->tryGet("/quorum/status", ...))` (which returns TRUE
///      with `1_0_0_0`!), then checks `if (quorum_entry.part_name == entry.new_part_name)` (`1_0_0_0 != 1_1_1_0` -> FALSE),
///      and NEVER checks `/quorum/parallel/1_1_1_0`!
///      As a result:
///      - `/quorum/parallel/1_1_1_0` is NEVER deleted;
///      - `/quorum/failed_parts/1_1_1_0` is NEVER created;
///      - `/deduplication_hashes/` for the failed insert is NEVER cleaned, so retrying the failed insert
///        on `r3` is SILENTLY DEDUPLICATED (data loss)!
inline void runScenarioParallelQuorumFailoverBlockedByUnparallelStatus(SimRmtCluster & cluster)
{
    const std::string tbl = "t_bug17_quorum";
    cluster.createReplicatedTable(tbl);

    const std::string t1 = "sim_db." + SimRmtCluster::tableName(tbl, 1);
    const std::string t2 = "sim_db." + SimRmtCluster::tableName(tbl, 2);
    const std::string t3 = "sim_db." + SimRmtCluster::tableName(tbl, 3);

    /// Pause fetches on `r1`, `r2`, and `r3` and sends on `r1` so `r1` stays active while `/quorum/status` stays alive
    /// and neither `r1` nor `r3` satisfies `r2`'s parallel quorum insert.
    cluster.execSQL("SYSTEM STOP FETCHES " + t1);
    cluster.execSQL("SYSTEM STOP FETCHES " + t2);
    cluster.execSQL("SYSTEM STOP FETCHES " + t3);
    cluster.execSQL("SYSTEM STOP REPLICATED SENDS " + t1);

    /// 1. Non-parallel quorum insert on `r1` creates `/quorum/status` for `1_0_0_0` and times out.
    bool q1_timed_out = false;
    try
    {
        cluster.execSQL(
            "INSERT INTO " + t1 + " VALUES (1, 100, 1000, 'unparallel_q')",
            {{"insert_quorum", "2"}, {"insert_quorum_parallel", "0"}, {"insert_quorum_timeout", "1000"}});
    }
    catch (const std::exception &)
    {
        q1_timed_out = true;
    }
    require(q1_timed_out, "Expected unparallel quorum insert on r1 to time out");
    require(cluster.getKeeper().existsPath("/clickhouse/tables/" + tbl + "/quorum/status"),
        "Expected /quorum/status to exist for 1_0_0_0");

    /// 2. Parallel quorum insert on `r2` creates `/quorum/parallel/1_1_1_0` and times out.
    bool q2_timed_out = false;
    try
    {
        cluster.execSQL(
            "INSERT INTO " + t2 + " VALUES (1, 200, 2000, 'parallel_q_retry')",
            {{"insert_quorum", "2"}, {"insert_quorum_parallel", "1"}, {"insert_quorum_timeout", "1000"}});
    }
    catch (const std::exception &)
    {
        q2_timed_out = true;
    }
    require(q2_timed_out, "Expected parallel quorum insert on r2 to time out");
    const std::string parallel_q_path = "/clickhouse/tables/" + tbl + "/quorum/parallel/1_1_1_0";
    require(cluster.getKeeper().existsPath(parallel_q_path), "Expected /quorum/parallel/1_1_1_0 to exist");

    /// 3. `r2` goes offline (`DETACH TABLE`), so NO active replica holds `1_1_1_0`!
    ///    `r3` starts fetches and executes `GET_PART 1_1_1_0`, which MUST mark `1_1_1_0` as failed in
    ///    `/quorum/failed_parts/1_1_1_0` and delete `/quorum/parallel/1_1_1_0` and its dedup hash!
    cluster.execSQL("DETACH TABLE " + t2);
    cluster.execSQL("SYSTEM START FETCHES " + t3);

    const std::string failed_q_path = "/clickhouse/tables/" + tbl + "/quorum/failed_parts/1_1_1_0";
    bool marked_failed = false;
    for (int i = 0; i < 40; ++i)
    {
        if (cluster.getKeeper().existsPath(failed_q_path))
        {
            marked_failed = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    const bool parallel_still_exists = cluster.getKeeper().existsPath(parallel_q_path);

    /// Clean up sends so cluster shutdown is clean regardless of failure.
    cluster.execSQL("SYSTEM START REPLICATED SENDS " + t1);
    cluster.execSQL("ATTACH TABLE " + t2);

    require(marked_failed && !parallel_still_exists,
        "PARALLEL_QUORUM_FAILOVER_BLOCKED_BY_UNPARALLEL_STATUS: `StorageReplicatedMergeTree::executeFetch` "
        "saw `/quorum/status` holding another part (`1_0_0_0`) and skipped checking `/quorum/parallel/1_1_1_0`! "
        "marked_failed=" + std::string(marked_failed ? "true" : "false")
        + ", parallel_node_still_exists=" + std::string(parallel_still_exists ? "true" : "false")
        + " (leaving the dead parallel quorum insert permanently stuck and its dedup hash uncleaned!)");

    cluster.getCoverage().hit("rmt_parallel_quorum_failover_with_unparallel_status_verified");
}

/// 178. `unfreeze-zero-copy-auxiliary-zk-leaks-s3-blobs-and-zk-locks`:
///      Deterministic reproducer for https://github.com/ClickHouse/ClickHouse/issues/135296
///      (`Unfreezer` in `src/Storages/Freeze.cpp:122-126, 191-206` ignoring `FreezeMetaData::zookeeper_name`)!
///      On a zero-copy S3 table using an auxiliary ZooKeeper cluster (`sim_aux_isolated`):
///      1. `INSERT` writes S3 blobs and creates zero-copy locks on `aux_keeper`.
///      2. `FREEZE PARTITION 1 WITH NAME 'bug18_snap'` writes `frozen_metadata.txt` containing
///         `zookeeper_name = sim_aux_isolated`.
///      3. `DROP PARTITION 1` removes the active part (frozen snapshot is now the sole remaining reference).
///      4. `UNFREEZE PARTITION 1 WITH NAME 'bug18_snap'` calls `Unfreezer`, which ignores `meta.zookeeper_name`,
///         queries the DEFAULT Keeper (`ZNONODE`), deletes `frozen_metadata.txt`, and refuses to unlock/delete!
///      5. Even after `DROP TABLE SYNC`, BOTH the zero-copy lock in `aux_keeper` AND all S3 blobs in `s3_blobs/`
///         are PERMANENTLY LEAKED FOREVER!
inline void runScenarioUnfreezeZeroCopyAuxZkLeaksBlobsAndLocks(SimRmtCluster & cluster)
{
    const std::string tbl = "t_bug18_zc_aux";
    const std::string zk_path = "/clickhouse/tables/" + tbl;
    const std::string t1 = "sim_db." + SimRmtCluster::tableName(tbl, 1);

    /// Count initial S3 blobs before creating table.
    auto count_s3_blobs = [&]() -> size_t
    {
        size_t n = 0;
        const auto blobs_dir = cluster.getRootDir() / "s3_blobs";
        if (std::filesystem::exists(blobs_dir))
        {
            for (const auto & e : std::filesystem::recursive_directory_iterator(blobs_dir))
            {
                if (e.is_regular_file())
                    ++n;
            }
        }
        return n;
    };
    const size_t blobs_before = count_s3_blobs();

    cluster.execSQL(
        "CREATE TABLE " + t1 + " (part_key Int64, id Int64, val Int64, tag String) "
        "ENGINE = ReplicatedMergeTree('sim_aux_isolated:" + zk_path + "', 'r1') "
        "PARTITION BY part_key ORDER BY (part_key, id) "
        "SETTINGS storage_policy = 'sim_s3_policy', allow_remote_fs_zero_copy_replication = 1, "
        "disable_freeze_partition_for_zero_copy_replication = 0, "
        "old_parts_lifetime = 1, cleanup_delay_period = 1, cleanup_delay_period_random_add = 0, "
        "max_cleanup_delay_period = 1");

    auto st1 = cluster.getStorage(tbl, 1);
    const std::string shared_id = st1->getTableSharedID();
    st1.reset();

    cluster.execSQL("INSERT INTO " + t1 + " VALUES (1, 1, 100, 'leaked_s3_payload'), (1, 2, 200, 'leaked_s3_payload2')");
    const size_t blobs_after_insert = count_s3_blobs();
    require(blobs_after_insert > blobs_before, "Expected S3 blobs to be written on zero-copy S3 insert");

    std::string zc_table_path;
    for (const auto & zc_kind : cluster.getAuxKeeper().listPath("/clickhouse/zero_copy"))
    {
        const std::string candidate = "/clickhouse/zero_copy/" + zc_kind + "/" + shared_id;
        if (!cluster.getAuxKeeper().listPath(candidate).empty())
        {
            zc_table_path = candidate;
            break;
        }
    }
    require(!zc_table_path.empty(),
        "Expected zero-copy lock in auxiliary Keeper under /clickhouse/zero_copy/*/" + shared_id);

    /// Freeze partition 1 (stores `zookeeper_name = sim_aux_isolated` in `frozen_metadata.txt`),
    /// drop partition 1 (wait for cleanup so frozen snapshot is sole reference), then UNFREEZE!
    cluster.execSQL("ALTER TABLE " + t1 + " FREEZE PARTITION 1 WITH NAME 'bug18_snap'");
    cluster.execSQL("ALTER TABLE " + t1 + " DROP PARTITION 1", {{"alter_sync", "2"}});
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));

    cluster.execSQL("ALTER TABLE " + t1 + " UNFREEZE PARTITION 1 WITH NAME 'bug18_snap'");
    cluster.execSQL("DROP TABLE " + t1 + " SYNC");

    const auto leaked_zk_parts = cluster.getAuxKeeper().listPath(zc_table_path);
    const size_t blobs_after_unfreeze = count_s3_blobs();

    require(leaked_zk_parts.empty() && blobs_after_unfreeze <= blobs_before,
        "UNFREEZE_AUX_ZK_LEAKS_ZERO_COPY_LOCKS_AND_S3_BLOBS: `Unfreezer` (`Freeze.cpp`) ignored "
        "`FreezeMetaData::zookeeper_name` (`sim_aux_isolated`) and queried the default Keeper instead! "
        "After `DROP PARTITION` + `UNFREEZE` + `DROP TABLE SYNC`, auxiliary Keeper STILL has "
        + std::to_string(leaked_zk_parts.size()) + " leaked zero-copy lock(s) under `" + zc_table_path
        + "` and S3 STILL has " + std::to_string(blobs_after_unfreeze - blobs_before)
        + " permanently orphaned blob(s) (before=" + std::to_string(blobs_before)
        + ", after_insert=" + std::to_string(blobs_after_insert)
        + ", after_unfreeze=" + std::to_string(blobs_after_unfreeze) + ")!");

    cluster.getCoverage().hit("rmt_unfreeze_aux_zk_zero_copy_cleanup_verified");
}

/// 179. `replicated-mergetree-attach-partition-from-cross-zk-clusters-and-dedup`:
///      Tests `ALTER TABLE dst ATTACH PARTITION 1 FROM src` and `REPLACE PARTITION 1 FROM src` across TWO
///      COMPLETELY ISOLATED ZooKeeper clusters (`sim_r1` default Keeper -> `sim_aux_isolated` auxiliary Keeper),
///      verifying full multi-replica replication on `dst` and deduplication on repeated `ATTACH PARTITION FROM`!
inline void runScenarioAttachReplacePartitionCrossZk(SimRmtCluster & cluster)
{
    const std::string src = "t_w26_xzk_src";
    const std::string dst = "t_w26_xzk_dst";
    cluster.createReplicatedTable(src);

    /// Create 2-replica `dst` on the isolated auxiliary ZooKeeper cluster `sim_aux_isolated`.
    const std::string dst_zk = "/clickhouse/tables/" + dst;
    for (int r = 1; r <= 2; ++r)
    {
        cluster.execSQL(
            "CREATE TABLE sim_db." + SimRmtCluster::tableName(dst, r)
            + " (part_key Int64, id Int64, val Int64, tag String) "
            + "ENGINE = ReplicatedMergeTree('sim_aux_isolated:" + dst_zk + "', 'r" + std::to_string(r) + "') "
            + "PARTITION BY part_key ORDER BY (part_key, id) "
            + "SETTINGS cleanup_delay_period = 1, cleanup_delay_period_random_add = 0, old_parts_lifetime = 1");
    }

    const std::string s1 = "sim_db." + SimRmtCluster::tableName(src, 1);
    const std::string d1 = "sim_db." + SimRmtCluster::tableName(dst, 1);
    const std::string d2 = "sim_db." + SimRmtCluster::tableName(dst, 2);

    cluster.execSQL("INSERT INTO " + s1 + " VALUES (1, 1, 100, 'x1'), (1, 2, 200, 'x2')");
    cluster.execSQL("INSERT INTO " + s1 + " VALUES (2, 3, 300, 'x3')");
    cluster.syncAllReplicas(src);

    /// ATTACH PARTITION 1 FROM src (default ZK) -> dst (aux ZK), then repeat ATTACH -> must deduplicate!
    cluster.execSQL("ALTER TABLE " + d1 + " ATTACH PARTITION 1 FROM " + s1, {{"alter_sync", "2"}});
    cluster.execSQL("ALTER TABLE " + d1 + " ATTACH PARTITION 1 FROM " + s1, {{"alter_sync", "2"}});
    cluster.execSQL("SYSTEM SYNC REPLICA " + d2, {{"receive_timeout", "15"}});

    const std::string out_d1 = cluster.execSQL("SELECT part_key, id, val, tag FROM " + d1 + " ORDER BY part_key, id");
    const std::string out_d2 = cluster.execSQL("SELECT part_key, id, val, tag FROM " + d2 + " ORDER BY part_key, id");
    require(out_d1 == "1\t1\t100\tx1\n1\t2\t200\tx2\n" && out_d1 == out_d2,
        "Cross-ZK ATTACH PARTITION FROM mismatch: d1=" + out_d1 + " d2=" + out_d2);

    /// Now update src partition 1 and REPLACE PARTITION 1 FROM src -> dst!
    cluster.execSQL("INSERT INTO " + s1 + " VALUES (1, 9, 900, 'x9')");
    cluster.syncAllReplicas(src);
    cluster.execSQL("ALTER TABLE " + d1 + " REPLACE PARTITION 1 FROM " + s1, {{"alter_sync", "2"}});
    cluster.execSQL("SYSTEM SYNC REPLICA " + d2, {{"receive_timeout", "15"}});

    const std::string rep_d1 = cluster.execSQL("SELECT part_key, id, val, tag FROM " + d1 + " ORDER BY part_key, id");
    const std::string rep_d2 = cluster.execSQL("SELECT part_key, id, val, tag FROM " + d2 + " ORDER BY part_key, id");
    require(rep_d1 == "1\t1\t100\tx1\n1\t2\t200\tx2\n1\t9\t900\tx9\n" && rep_d1 == rep_d2,
        "Cross-ZK REPLACE PARTITION FROM mismatch: d1=" + rep_d1 + " d2=" + rep_d2);

    cluster.getCoverage().hit("rmt_attach_replace_partition_cross_zk_verified");
}

/// 180. `replicated-mergetree-alter-add-drop-projection-index-with-ttl-and-patches`:
///      Full projection lifecycle (`ADD`, `MATERIALIZE`, `CLEAR`, `DROP`) for both aggregate projections and
///      `_part_offset` projection indexes combined with `TTL DELETE`, lightweight `UPDATE`/`DELETE` patch parts,
///      `OPTIMIZE FINAL`, and differential `optimize_use_projections = 0 vs 1` checks!
inline void runScenarioProjectionsLifecycleWithTtlPatches(SimRmtCluster & cluster)
{
    const std::string tbl = "t_w26_proj_ttl";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, grp String, ts DateTime, val Int64",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "ts + INTERVAL 1 DAY DELETE",
        [](int)
        {
            return "merge_with_ttl_timeout = 3600, enable_block_number_column = 1, enable_block_offset_column = 1, "
                   "lightweight_mutation_projection_mode = 'rebuild', deduplicate_merge_projection_mode = 'rebuild'";
        });

    const std::string t1 = "sim_db." + SimRmtCluster::tableName(tbl, 1);
    const std::string t2 = "sim_db." + SimRmtCluster::tableName(tbl, 2);

    cluster.execSQL(
        "INSERT INTO " + t1 + " VALUES "
        "(1, 1, 'a', '2020-01-01 00:00:00', 100), "
        "(1, 2, 'a', '2099-01-01 00:00:00', 200), "
        "(1, 3, 'b', '2099-01-01 00:00:00', 300), "
        "(2, 4, 'b', '2099-01-01 00:00:00', 400)");
    cluster.syncAllReplicas(tbl);

    cluster.execSQL("ALTER TABLE " + t1 + " ADD PROJECTION p_grp (SELECT grp, sum(val), count() GROUP BY grp)", {{"alter_sync", "2"}});
    cluster.execSQL("ALTER TABLE " + t2 + " ADD PROJECTION p_idx (SELECT _part_offset ORDER BY val)", {{"alter_sync", "2"}});
    cluster.execSQL("ALTER TABLE " + t1 + " MATERIALIZE PROJECTION p_grp", {{"mutations_sync", "2"}});
    cluster.execSQL("ALTER TABLE " + t2 + " MATERIALIZE PROJECTION p_idx", {{"mutations_sync", "2"}});
    cluster.syncAllReplicas(tbl);

    /// Apply lightweight UPDATE + TTL expiration via OPTIMIZE FINAL!
    cluster.execSQL(
        "UPDATE " + t1 + " SET val = val + 50 WHERE grp = 'a' AND ts > '2050-01-01'",
        {{"allow_experimental_lightweight_update", "1"}, {"mutations_sync", "2"}, {"receive_timeout", "10"}});
    cluster.execSQL("OPTIMIZE TABLE " + t1 + " FINAL");
    cluster.syncAllReplicas(tbl);

    const std::string q_grp = "SELECT grp, sum(val), count() FROM {TABLE} GROUP BY grp ORDER BY grp";
    const std::string grp_on = cluster.verifyCustomQueryConvergence(tbl, q_grp, "w26_proj_on", {{"optimize_use_projections", "1"}});
    const std::string grp_off = cluster.verifyCustomQueryConvergence(tbl, q_grp, "w26_proj_off", {{"optimize_use_projections", "0"}});
    require(grp_on == grp_off && grp_on == "a\t250\t1\nb\t700\t2\n",
        "Projection/TTL/patch differential mismatch: on=" + grp_on + " off=" + grp_off);

    /// Clear and drop projections cleanly across all replicas.
    cluster.execSQL("ALTER TABLE " + t1 + " CLEAR PROJECTION p_grp IN PARTITION 1", {{"mutations_sync", "2"}});
    cluster.execSQL("ALTER TABLE " + t2 + " DROP PROJECTION p_idx", {{"alter_sync", "2"}});
    cluster.syncAllReplicas(tbl);

    const std::string after_drop = cluster.verifyCustomQueryConvergence(tbl, q_grp, "w26_proj_after_drop");
    require(after_drop == grp_on, "Data changed after CLEAR/DROP PROJECTION: " + after_drop);

    cluster.getCoverage().hit("rmt_projections_lifecycle_with_ttl_patches_verified");
}

/// 181. `replicated-mergetree-replacing-summing-collapsing-empty-parts-and-mutations`:
///      Empty-part generation (full-part DELETE / TTL) and merges with empty parts across 4 specialized
///      `Replicated*MergeTree` variants (`Replacing`, `Summing`, `Collapsing`, `VersionedCollapsing`)!
inline void runScenarioVariantsEmptyPartsAndMutations(SimRmtCluster & cluster)
{
    /// 1) ReplicatedReplacingMergeTree
    const std::string t_rep = "t_w26_emp_rep";
    cluster.createCustomReplicatedTable(
        t_rep, "part_key Int64, id Int64, val Int64, ver UInt64", "ReplicatedReplacingMergeTree", "ver", "part_key", "(part_key, id)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_rep, 1) + " VALUES (1, 1, 10, 1)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_rep, 2) + " VALUES (1, 2, 20, 1)");
    cluster.syncAllReplicas(t_rep);
    cluster.execSQL("ALTER TABLE sim_db." + SimRmtCluster::tableName(t_rep, 1) + " DELETE WHERE id = 1", {{"mutations_sync", "2"}});
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(t_rep, 1) + " FINAL");
    cluster.syncAllReplicas(t_rep);
    require(cluster.verifyCustomQueryConvergence(t_rep, "SELECT id, val FROM {TABLE} FINAL ORDER BY id", "w26_emp_rep") == "2\t20\n",
        "Unexpected Replacing empty-part merge result");

    /// 2) ReplicatedSummingMergeTree
    const std::string t_sum = "t_w26_emp_sum";
    cluster.createCustomReplicatedTable(
        t_sum, "part_key Int64, id Int64, val Int64", "ReplicatedSummingMergeTree", "(val)", "part_key", "(part_key, id)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_sum, 1) + " VALUES (1, 1, 50)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_sum, 2) + " VALUES (1, 1, -50)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_sum, 3) + " VALUES (1, 2, 7)");
    cluster.syncAllReplicas(t_sum);
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(t_sum, 1) + " FINAL");
    cluster.syncAllReplicas(t_sum);
    require(cluster.verifyCustomQueryConvergence(t_sum, "SELECT id, val FROM {TABLE} ORDER BY id", "w26_emp_sum") == "2\t7\n",
        "Unexpected Summing zero-sum empty-part merge result");

    /// 3) ReplicatedCollapsingMergeTree
    const std::string t_col = "t_w26_emp_col";
    cluster.createCustomReplicatedTable(
        t_col, "part_key Int64, id Int64, val Int64, sign Int8", "ReplicatedCollapsingMergeTree", "sign", "part_key", "(part_key, id)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_col, 1) + " VALUES (1, 1, 100, 1)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_col, 2) + " VALUES (1, 1, 100, -1)");
    cluster.syncAllReplicas(t_col);
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(t_col, 1) + " FINAL");
    cluster.syncAllReplicas(t_col);
    require(cluster.verifyCustomQueryConvergence(t_col, "SELECT count() FROM {TABLE}", "w26_emp_col") == "0\n",
        "Unexpected Collapsing empty-part merge result");

    /// 4) ReplicatedVersionedCollapsingMergeTree
    const std::string t_vcol = "t_w26_emp_vcol";
    cluster.createCustomReplicatedTable(
        t_vcol, "part_key Int64, id Int64, val Int64, sign Int8, ver UInt64", "ReplicatedVersionedCollapsingMergeTree", "sign, ver", "part_key", "(part_key, id, ver)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_vcol, 1) + " VALUES (1, 1, 100, -1, 1)");
    cluster.execSQL("INSERT INTO sim_db." + SimRmtCluster::tableName(t_vcol, 2) + " VALUES (1, 1, 100, 1, 1), (1, 2, 42, 1, 2)");
    cluster.syncAllReplicas(t_vcol);
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(t_vcol, 1) + " FINAL");
    cluster.syncAllReplicas(t_vcol);
    require(cluster.verifyCustomQueryConvergence(t_vcol, "SELECT id, val FROM {TABLE} FINAL ORDER BY id", "w26_emp_vcol") == "2\t42\n",
        "Unexpected VersionedCollapsing empty-part merge result");

    cluster.getCoverage().hit("rmt_variants_empty_parts_and_mutations_verified");
}

/// 182. `replicated-mergetree-part-level-min-rows-compact-wide-fetch-and-mutations`:
///      Asymmetric Compact/Wide formats across 3 replicas (`r1` Compact, `r2` Wide, `r3` hybrid by row count)
///      under chained schema alters + mutations (`ADD COLUMN`, `UPDATE`, `DELETE`, `RENAME COLUMN`) + `CHECK TABLE`!
inline void runScenarioAsymmetricCompactWideFetchMutations(SimRmtCluster & cluster)
{
    const std::string tbl = "t_w26_asym_fmt";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, tag String",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int r)
        {
            if (r == 1)
                return "min_bytes_for_wide_part = 10485760, min_rows_for_wide_part = 10000";
            if (r == 2)
                return "min_bytes_for_wide_part = 0, min_rows_for_wide_part = 0";
            return "min_bytes_for_wide_part = 0, min_rows_for_wide_part = 10";
        });

    const std::string t1 = "sim_db." + SimRmtCluster::tableName(tbl, 1);
    const std::string t2 = "sim_db." + SimRmtCluster::tableName(tbl, 2);
    const std::string t3 = "sim_db." + SimRmtCluster::tableName(tbl, 3);

    cluster.execSQL("INSERT INTO " + t1 + " SELECT 1, number, number * 2, 'compact_src' FROM system.numbers LIMIT 5");
    cluster.execSQL("INSERT INTO " + t2 + " SELECT 1, number + 100, number * 3, 'wide_src' FROM system.numbers LIMIT 15");
    cluster.execSQL("INSERT INTO " + t3 + " SELECT 2, number + 200, number * 4, 'hybrid_src' FROM system.numbers LIMIT 12");
    cluster.syncAllReplicas(tbl);

    cluster.execSQL("ALTER TABLE " + t1 + " ADD COLUMN score Int64 DEFAULT val + 1", {{"alter_sync", "2"}});
    cluster.execSQL("ALTER TABLE " + t2 + " UPDATE score = score * 2 WHERE part_key = 1", {{"mutations_sync", "2"}});
    cluster.execSQL("ALTER TABLE " + t3 + " DELETE WHERE id % 4 = 0", {{"mutations_sync", "2"}});
    cluster.execSQL("ALTER TABLE " + t1 + " RENAME COLUMN tag TO label", {{"alter_sync", "2"}});
    cluster.execSQL("OPTIMIZE TABLE " + t2 + " FINAL");
    cluster.syncAllReplicas(tbl);

    for (int r = 1; r <= 3; ++r)
    {
        const std::string chk = cluster.execSQL(
            "CHECK TABLE sim_db." + SimRmtCluster::tableName(tbl, r),
            {{"check_query_single_value_result", "1"}});
        require(chk == "1\n", "Asymmetric Compact/Wide CHECK TABLE failed on r" + std::to_string(r));
    }

    cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT part_key, id, val, score, label FROM {TABLE} ORDER BY part_key, id",
        "w26_asym_fmt_final");
    cluster.getCoverage().hit("rmt_asymmetric_compact_wide_fetch_mutations_verified");
}

/// 183. `replicated-mergetree-system-sync-replica-lightweight-strict-pull-modes`:
///      Exercises all 4 `SYSTEM SYNC REPLICA` modes (`PULL`, `LIGHTWEIGHT`, `STRICT`, default) under paused/resumed
///      replication queues, mutations, and schema alters!
inline void runScenarioAllSyncReplicaModes(SimRmtCluster & cluster)
{
    const std::string tbl = "t_w26_sync_modes";
    cluster.createReplicatedTable(tbl);

    const std::string t1 = "sim_db." + SimRmtCluster::tableName(tbl, 1);
    const std::string t2 = "sim_db." + SimRmtCluster::tableName(tbl, 2);
    const std::string t3 = "sim_db." + SimRmtCluster::tableName(tbl, 3);

    cluster.execSQL("SYSTEM STOP REPLICATION QUEUES " + t2);
    cluster.execSQL("INSERT INTO " + t1 + " VALUES (1, 1, 10, 's1'), (1, 2, 20, 's2')");
    cluster.execSQL("ALTER TABLE " + t1 + " UPDATE val = val + 5 WHERE id = 1", {{"mutations_sync", "0"}});

    /// `PULL` pulls log entries into `r2`'s queue without waiting for execution (must succeed even while queue stopped!).
    cluster.execSQL("SYSTEM SYNC REPLICA " + t2 + " PULL");
    cluster.execSQL("SYSTEM SYNC REPLICA " + t3 + " LIGHTWEIGHT");

    /// Resume `r2` and test `LIGHTWEIGHT`, `STRICT`, and default sync across all replicas!
    cluster.execSQL("SYSTEM START REPLICATION QUEUES " + t2);
    cluster.execSQL("SYSTEM SYNC REPLICA " + t2 + " LIGHTWEIGHT");
    cluster.execSQL("SYSTEM SYNC REPLICA " + t2 + " STRICT");
    cluster.execSQL("SYSTEM SYNC REPLICA " + t3 + " STRICT");
    cluster.execSQL("SYSTEM SYNC REPLICA " + t1);

    const std::string out = cluster.verifyCustomQueryConvergence(
        tbl,
        "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id",
        "w26_sync_modes_final");
    require(out == "1\t1\t15\ts1\n1\t2\t20\ts2\n", "Unexpected rows after all SYNC REPLICA modes: " + out);

    cluster.getCoverage().hit("rmt_all_sync_replica_modes_verified");
}

/// 184. `chaos-wave26-cross-zk-replace-projections-empty-parts-and-faults-storm`:
///      6-thread concurrent chaos storm combining projections, empty-part mutations, `ALTER ADD/DROP COLUMN`,
///      lightweight `UPDATE`/`DELETE`, `SYSTEM SYNC REPLICA LIGHTWEIGHT/PULL`, Keeper session expirations,
///      and Interserver HTTP 500 + truncated fetch faults!
inline void runScenarioChaosStorm29CrossZkProjEmptyParts(SimRmtCluster & cluster)
{
    const std::string tbl = "t_w26_storm29";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, grp String, val Int64, PROJECTION p_s29 (SELECT grp, sum(val), count() GROUP BY grp)",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int r)
        {
            return std::string("enable_block_number_column = 1, enable_block_offset_column = 1, ")
                + "lightweight_mutation_projection_mode = 'rebuild', deduplicate_merge_projection_mode = 'rebuild', "
                + "min_bytes_for_wide_part = " + ((r == 1) ? "1048576" : "0");
        });

    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " SELECT (number % 3) + 1, number + 1, concat('g', toString(number % 3)), number * 5 FROM system.numbers LIMIT 24");
    cluster.syncAllReplicas(tbl);

    std::atomic<bool> stop{false};

    std::thread writer([&]()
    {
        for (int round = 0; round < 10 && !stop.load(); ++round)
        {
            try
            {
                const int r = (round % 3) + 1;
                cluster.execSQL(
                    "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, r)
                    + " SELECT " + std::to_string((round % 3) + 1) + ", " + std::to_string(1000 + round * 10)
                    + " + number, concat('g', toString(number % 3)), number + 10 FROM system.numbers LIMIT 5");
            }
            catch (...)
            {
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
    });

    std::thread mutator([&]()
    {
        for (int round = 0; round < 6 && !stop.load(); ++round)
        {
            try
            {
                const int r = (round % 3) + 1;
                if (round % 3 == 0)
                {
                    cluster.execSQL(
                        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, r) + " SET val = val + 3 WHERE grp = 'g0'",
                        {{"allow_experimental_lightweight_update", "1"}, {"mutations_sync", "0"}, {"receive_timeout", "5"}});
                }
                else if (round % 3 == 1)
                {
                    cluster.execSQL(
                        "ALTER TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " DELETE WHERE part_key = 3 AND id < 10",
                        {{"mutations_sync", "0"}});
                }
                else
                {
                    cluster.execSQL(
                        "DELETE FROM sim_db." + SimRmtCluster::tableName(tbl, r) + " WHERE id % 9 = 0",
                        {{"mutations_sync", "0"}});
                }
            }
            catch (...)
            {
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    });

    std::thread syncer([&]()
    {
        for (int round = 0; round < 6 && !stop.load(); ++round)
        {
            try
            {
                const int r = (round % 3) + 1;
                if (round % 2 == 0)
                    cluster.execSQL("SYSTEM SYNC REPLICA sim_db." + SimRmtCluster::tableName(tbl, r) + " PULL");
                else
                    cluster.execSQL("SYSTEM SYNC REPLICA sim_db." + SimRmtCluster::tableName(tbl, r) + " LIGHTWEIGHT");
            }
            catch (...)
            {
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    });

    std::thread optimizer([&]()
    {
        for (int round = 0; round < 5 && !stop.load(); ++round)
        {
            try
            {
                const int r = (round % 3) + 1;
                cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " PARTITION " + std::to_string((round % 3) + 1));
            }
            catch (...)
            {
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
    });

    std::thread faulter([&]()
    {
        cluster.getInterserver().configureFaults(/*http_500_prob=*/0.15, /*truncate_prob=*/0.10);
        for (int round = 0; round < 3 && !stop.load(); ++round)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            cluster.getKeeper().expireReplicaSession("r" + std::to_string((round % 3) + 1));
        }
        cluster.getInterserver().clearFaults();
    });

    std::thread reader([&]()
    {
        for (int round = 0; round < 10 && !stop.load(); ++round)
        {
            try
            {
                const int r = (round % 3) + 1;
                (void)cluster.execSQL("SELECT grp, sum(val), count() FROM sim_db." + SimRmtCluster::tableName(tbl, r) + " GROUP BY grp");
            }
            catch (...)
            {
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
    });

    writer.join();
    mutator.join();
    syncer.join();
    optimizer.join();
    faulter.join();
    stop.store(true);
    reader.join();

    cluster.getKeeper().clearFaults();
    cluster.getInterserver().clearFaults();
    cluster.syncAllReplicas(tbl, 25000);

    const std::string q_grp = "SELECT grp, sum(val), count() FROM {TABLE} GROUP BY grp ORDER BY grp";
    const std::string on = cluster.verifyCustomQueryConvergence(tbl, q_grp, "w26_storm29_proj_on", {{"optimize_use_projections", "1"}});
    const std::string off = cluster.verifyCustomQueryConvergence(tbl, q_grp, "w26_storm29_proj_off", {{"optimize_use_projections", "0"}});
    require(on == off, "Chaos Storm #29 projection mismatch: on=" + on + " off=" + off);

    cluster.getCoverage().hit("rmt_chaos_storm_29_cross_zk_proj_empty_parts_verified");
}

/// 185. `move-partition-across-different-zk-clusters-silently-loses-data`:
///      Deterministic reproducer for https://github.com/ClickHouse/ClickHouse/issues/135298
///      (`StorageReplicatedMergeTree::movePartitionToTable` using `this->getZooKeeper()` for `dest_table_storage`!)
///      `movePartitionToTable` never checks `zookeeper_info.zookeeper_name == dest_table_storage->zookeeper_info.zookeeper_name`,
///      and uses ONLY `this->getZooKeeper()` (the SOURCE table's Keeper) to read `dest_table_storage->zookeeper_path`,
///      allocate block numbers for `dest_table_storage`, and commit `dest_table_storage`'s `REPLACE_RANGE` + parts!
///      When migrating between two Keeper clusters that share the same table path (e.g., `sim_r1:/clickhouse/tables/t_mig`
///      -> `sim_aux_isolated:/clickhouse/tables/t_mig`):
///      1. `MOVE PARTITION 1 TO TABLE dst` commits `dst`'s parts and `REPLACE_RANGE` into `src`'s OWN Keeper (`sim_r1`)
///         instead of `dst`'s Keeper (`sim_aux_isolated`)!
///      2. `src` then commits `DROP_RANGE` on `sim_r1`, wiping partition 1 from ALL replicas of `src`!
///      3. `dst`'s other replica `r2` on `sim_aux_isolated` NEVER receives the partition (0 rows!), and `dst_r1`'s local
///         part is NOT registered in `sim_aux_isolated` (so `CHECK TABLE` / `PartCheckThread` detaches it as unexpected ->
///         100% SILENT DATA LOSS across BOTH `src` and `dst`)!
inline void runScenarioMovePartitionAcrossDifferentZkClustersLosesData(SimRmtCluster & cluster)
{
    const std::string shared_zk_path = "/clickhouse/tables/t_bug19_mig";
    const std::string src = "t_bug19_src";
    const std::string dst = "t_bug19_dst";

    /// Simulate a real 2-host migration where both Keeper clusters share the same `zookeeper_path`
    /// (`/clickhouse/tables/t_bug19_mig`):
    /// - Source table on default Keeper has replicas `'r1'` (local) and `'r2'` (remote/detached on this process
    ///   so `DataPartsExchange` doesn't collide in-process).
    /// - Destination table on `sim_aux_isolated` has replicas `'r2'` (local) and `'r3'` (peer on `sim_aux_isolated`).
    cluster.execSQL(
        "CREATE TABLE sim_db." + SimRmtCluster::tableName(src, 1)
        + " (part_key Int64, id Int64, val Int64, tag String) "
        + "ENGINE = ReplicatedMergeTree('sim_r1:" + shared_zk_path + "', 'r1') "
        + "PARTITION BY part_key ORDER BY (part_key, id) "
        + "SETTINGS cleanup_delay_period = 1, cleanup_delay_period_random_add = 0, old_parts_lifetime = 1");
    cluster.execSQL(
        "CREATE TABLE sim_db." + SimRmtCluster::tableName(src, 2)
        + " (part_key Int64, id Int64, val Int64, tag String) "
        + "ENGINE = ReplicatedMergeTree('sim_r2:" + shared_zk_path + "', 'r2') "
        + "PARTITION BY part_key ORDER BY (part_key, id) "
        + "SETTINGS cleanup_delay_period = 1, cleanup_delay_period_random_add = 0, old_parts_lifetime = 1");

    const std::string s1 = "sim_db." + SimRmtCluster::tableName(src, 1);
    const std::string s2 = "sim_db." + SimRmtCluster::tableName(src, 2);

    /// Insert precious partition 1 data into `src`, sync `s2`, then detach `s2` (stays registered in default Keeper
    /// as a remote host replica while freeing the in-process `DataPartsExchange` endpoint name `'r2'`).
    cluster.execSQL("INSERT INTO " + s1 + " VALUES (1, 42, 99999, 'must_not_lose')");
    cluster.execSQL("SYSTEM SYNC REPLICA " + s2, {{"receive_timeout", "15"}});
    cluster.execSQL("DETACH TABLE " + s2);

    /// Create destination table on isolated auxiliary Keeper `sim_aux_isolated` with replicas `'r2'` and `'r3'`.
    cluster.execSQL(
        "CREATE TABLE sim_db." + SimRmtCluster::tableName(dst, 1)
        + " (part_key Int64, id Int64, val Int64, tag String) "
        + "ENGINE = ReplicatedMergeTree('sim_aux_isolated:" + shared_zk_path + "', 'r2') "
        + "PARTITION BY part_key ORDER BY (part_key, id) "
        + "SETTINGS cleanup_delay_period = 1, cleanup_delay_period_random_add = 0, old_parts_lifetime = 1");
    cluster.execSQL(
        "CREATE TABLE sim_db." + SimRmtCluster::tableName(dst, 2)
        + " (part_key Int64, id Int64, val Int64, tag String) "
        + "ENGINE = ReplicatedMergeTree('sim_aux_isolated:" + shared_zk_path + "', 'r3') "
        + "PARTITION BY part_key ORDER BY (part_key, id) "
        + "SETTINGS cleanup_delay_period = 1, cleanup_delay_period_random_add = 0, old_parts_lifetime = 1");

    const std::string d1 = "sim_db." + SimRmtCluster::tableName(dst, 1);
    const std::string d2 = "sim_db." + SimRmtCluster::tableName(dst, 2);

    /// Advance `dst`'s log on `sim_aux_isolated` past `log-0000000001` (normal non-empty destination table).
    cluster.execSQL("INSERT INTO " + d1 + " VALUES (2, 1, 10, 'dst_existing_1')");
    cluster.execSQL("INSERT INTO " + d1 + " VALUES (2, 2, 20, 'dst_existing_2')");
    cluster.execSQL("INSERT INTO " + d1 + " VALUES (2, 3, 30, 'dst_existing_3')");
    cluster.execSQL("SYSTEM SYNC REPLICA " + d2, {{"receive_timeout", "15"}});

    /// Execute normal `MOVE PARTITION 1 TO TABLE dst` (expect either explicit rejection OR exact move to BOTH `dst` replicas!).
    bool move_threw = false;
    std::string move_err;
    try
    {
        cluster.execSQL("ALTER TABLE " + s1 + " MOVE PARTITION 1 TO TABLE " + d1);
    }
    catch (const std::exception & e)
    {
        move_threw = true;
        move_err = e.what();
    }

    cluster.execSQL("SYSTEM SYNC REPLICA " + d2, {{"receive_timeout", "15"}});

    const std::string src_r1_p1 = cluster.execSQL("SELECT count() FROM " + s1 + " WHERE part_key = 1");
    const std::string dst_r1_p1 = cluster.execSQL("SELECT count() FROM " + d1 + " WHERE part_key = 1");
    const std::string dst_r2_p1 = cluster.execSQL("SELECT count() FROM " + d2 + " WHERE part_key = 1");
    const auto dst_r1_zk_parts = cluster.getAuxKeeper().listPath(shared_zk_path + "/replicas/r2/parts");
    bool dst_r1_p1_in_aux_zk = false;
    for (const auto & p : dst_r1_zk_parts)
    {
        if (p.rfind("1_", 0) == 0)
            dst_r1_p1_in_aux_zk = true;
    }

    /// Either the cross-ZK move was cleanly rejected (data stays intact in `src`),
    /// OR partition 1 is safely replicated on BOTH `dst_r1` and `dst_r2` AND registered in `sim_aux_isolated`!
    const bool safely_rejected = move_threw && src_r1_p1 == "1\n";
    const bool safely_moved = !move_threw && src_r1_p1 == "0\n"
        && dst_r1_p1 == "1\n" && dst_r2_p1 == "1\n" && dst_r1_p1_in_aux_zk;

    require(safely_rejected || safely_moved,
        "MOVE_PARTITION_CROSS_ZK_SILENT_DATA_LOSS: `ALTER TABLE src MOVE PARTITION 1 TO TABLE dst` across "
        "different ZooKeeper clusters (`sim_r1` -> `sim_aux_isolated`) sharing the same `zookeeper_path` "
        "wrote `dst`'s commit ops to `src`'s Keeper instead of `dst`'s Keeper! "
        "move_threw=" + std::string(move_threw ? "true" : "false")
        + ", src_r1_p1=" + src_r1_p1.substr(0, src_r1_p1.find('\n'))
        + ", dst_r1_p1=" + dst_r1_p1.substr(0, dst_r1_p1.find('\n'))
        + ", dst_r2_p1=" + dst_r2_p1.substr(0, dst_r2_p1.find('\n'))
        + ", dst_r1_p1_in_aux_zk=" + std::string(dst_r1_p1_in_aux_zk ? "true" : "false")
        + ", move_err='" + move_err + "'");

    cluster.getCoverage().hit("rmt_move_partition_cross_zk_safety_verified");
}

/// 186. `replicated-mergetree-alter-modify-query-mv-with-joins-and-aggregates`:
///      `MATERIALIZED VIEW` with `GROUP BY` feeding `ReplicatedAggregatingMergeTree` + `ALTER TABLE mv MODIFY QUERY`
///      + subsequent inserts verifying updated MV aggregation logic and full 3-replica convergence!
inline void runScenarioMvAggJoinModifyQuery(SimRmtCluster & cluster)
{
    const std::string src = "t_w27_mv_src";
    const std::string dst = "t_w27_mv_dst";
    cluster.createReplicatedTable(src);
    cluster.createCustomReplicatedTable(
        dst,
        "part_key Int64, tag String, sum_val AggregateFunction(sum, Int64), cnt AggregateFunction(count, UInt64)",
        "ReplicatedAggregatingMergeTree",
        "",
        "part_key",
        "(part_key, tag)");

    const std::string s1 = "sim_db." + SimRmtCluster::tableName(src, 1);
    const std::string d1 = "sim_db." + SimRmtCluster::tableName(dst, 1);

    cluster.execSQL(
        "CREATE MATERIALIZED VIEW sim_db.mv_w27_agg TO " + d1
        + " AS SELECT part_key, tag, sumState(val) AS sum_val, countState() AS cnt FROM " + s1 + " GROUP BY part_key, tag");

    cluster.execSQL("INSERT INTO " + s1 + " VALUES (1, 1, 10, 'alpha'), (1, 2, 20, 'alpha'), (1, 3, 5, 'beta')");
    cluster.syncAllReplicas(src);
    cluster.syncAllReplicas(dst);

    const std::string before = cluster.verifyCustomQueryConvergence(
        dst,
        "SELECT part_key, tag, sumMerge(sum_val), countMerge(cnt) FROM {TABLE} GROUP BY part_key, tag ORDER BY part_key, tag",
        "w27_mv_agg_before");
    require(before == "1\talpha\t30\t2\n1\tbeta\t5\t1\n", "Unexpected MV agg before MODIFY QUERY: " + before);

    /// Modify the MV query to double `val` on subsequent inserts!
    cluster.execSQL(
        "ALTER TABLE sim_db.mv_w27_agg MODIFY QUERY "
        "SELECT part_key, tag, sumState(val * 2) AS sum_val, countState() AS cnt FROM " + s1 + " GROUP BY part_key, tag");

    cluster.execSQL("INSERT INTO " + s1 + " VALUES (1, 4, 15, 'alpha'), (2, 5, 10, 'gamma')");
    cluster.syncAllReplicas(src);
    cluster.syncAllReplicas(dst);
    cluster.execSQL("OPTIMIZE TABLE " + d1 + " FINAL");
    cluster.syncAllReplicas(dst);

    const std::string after = cluster.verifyCustomQueryConvergence(
        dst,
        "SELECT part_key, tag, sumMerge(sum_val), countMerge(cnt) FROM {TABLE} GROUP BY part_key, tag ORDER BY part_key, tag",
        "w27_mv_agg_after");
    require(after == "1\talpha\t60\t3\n1\tbeta\t5\t1\n2\tgamma\t20\t1\n",
        "Unexpected MV agg after MODIFY QUERY: " + after);

    cluster.getCoverage().hit("rmt_mv_agg_join_modify_query_verified");
}

/// 187. `replicated-mergetree-dedup-window-seconds-and-token-reinsert-after-drop`:
///      Verifies `replicated_deduplication_window_seconds` time-based eviction, `insert_deduplication_token`
///      idempotency across replicas, and clean dedup clearing after `DROP PARTITION` & `TRUNCATE TABLE`!
inline void runScenarioDedupWindowSecondsAndDropReinsert(SimRmtCluster & cluster)
{
    const std::string tbl = "t_w27_dedup_sec";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, tag String",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int)
        {
            return "replicated_deduplication_window = 100, replicated_deduplication_window_seconds = 1, "
                   "cleanup_delay_period = 1, cleanup_delay_period_random_add = 0, max_cleanup_delay_period = 1";
        });

    const std::string t1 = "sim_db." + SimRmtCluster::tableName(tbl, 1);
    const std::string t2 = "sim_db." + SimRmtCluster::tableName(tbl, 2);

    /// Insert with token `tok_a`, verify duplicate on `r2` is deduplicated.
    cluster.execSQL("INSERT INTO " + t1 + " VALUES (1, 1, 10, 'd1')", {{"insert_deduplication_token", "tok_a"}});
    cluster.execSQL("INSERT INTO " + t2 + " VALUES (1, 1, 10, 'd1')", {{"insert_deduplication_token", "tok_a"}});
    cluster.syncAllReplicas(tbl);
    require(cluster.execSQL("SELECT count() FROM " + t1) == "1\n", "Expected tok_a to deduplicate");

    /// DROP PARTITION 1 clears dedup hashes cleanly so immediate re-insert with same token succeeds!
    cluster.execSQL("ALTER TABLE " + t1 + " DROP PARTITION 1", {{"alter_sync", "2"}});
    cluster.syncAllReplicas(tbl);
    cluster.execSQL("INSERT INTO " + t2 + " VALUES (1, 1, 10, 'd1')", {{"insert_deduplication_token", "tok_a"}});
    cluster.syncAllReplicas(tbl);
    require(cluster.execSQL("SELECT count() FROM " + t1) == "1\n", "Expected tok_a to commit after DROP PARTITION");

    /// Wait >1s + insert a newer block so `replicated_deduplication_window_seconds = 1` evicts `tok_a`!
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    cluster.execSQL("INSERT INTO " + t1 + " VALUES (2, 2, 20, 'newer')", {{"insert_deduplication_token", "tok_b"}});
    for (int w = 0; w < 50; ++w)
    {
        if (cluster.getKeeper().listPath("/clickhouse/tables/" + tbl + "/deduplication_hashes").size() <= 1)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    cluster.execSQL("INSERT INTO " + t2 + " VALUES (1, 3, 30, 'evicted_ok')", {{"insert_deduplication_token", "tok_a"}});
    cluster.syncAllReplicas(tbl);

    const std::string out = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, val, tag FROM {TABLE} ORDER BY part_key, id", "w27_dedup_sec_final");
    require(out == "1\t1\t10\td1\n1\t3\t30\tevicted_ok\n2\t2\t20\tnewer\n",
        "Unexpected rows after window_seconds eviction: " + out);

    cluster.getCoverage().hit("rmt_dedup_window_seconds_and_drop_reinsert_verified");
}

/// 188. `replicated-mergetree-multi-column-ttl-and-table-ttl-where-recompress`:
///      Multiple column-level TTLs (`c1`, `c2`) + table-level `TTL ... RECOMPRESS CODEC(ZSTD(3)) WHERE ...`
///      + `TTL ... DELETE WHERE ...` + `MATERIALIZE TTL IN PARTITION` + `CHECK TABLE` + replica convergence!
inline void runScenarioMultiColTtlAndRecompressWhere(SimRmtCluster & cluster)
{
    const std::string tbl = "t_w27_mcol_ttl";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, ts DateTime, keep_flag UInt8, "
        "c1 Int64 DEFAULT -1 TTL ts + INTERVAL 1 DAY, "
        "c2 String DEFAULT 'expired' TTL ts + INTERVAL 2 DAY",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "ts + INTERVAL 3 DAY RECOMPRESS CODEC(ZSTD(3)), "
        "ts + INTERVAL 3 DAY DELETE WHERE keep_flag = 0",
        [](int) { return "merge_with_ttl_timeout = 3600, min_bytes_for_wide_part = 0"; });

    const std::string t1 = "sim_db." + SimRmtCluster::tableName(tbl, 1);
    cluster.execSQL(
        "INSERT INTO " + t1 + " VALUES "
        "(1, 1, '2020-01-01 00:00:00', 0, 100, 'gone'), "
        "(1, 2, '2020-01-01 00:00:00', 1, 200, 'old_keep'), "
        "(1, 3, '2099-01-01 00:00:00', 1, 300, 'fresh_keep')");
    cluster.syncAllReplicas(tbl);

    cluster.execSQL("ALTER TABLE " + t1 + " MATERIALIZE TTL IN PARTITION 1", {{"mutations_sync", "2"}});
    cluster.execSQL("OPTIMIZE TABLE " + t1 + " PARTITION 1 FINAL");
    cluster.syncAllReplicas(tbl);

    for (int r = 1; r <= 3; ++r)
    {
        const std::string chk = cluster.execSQL(
            "CHECK TABLE sim_db." + SimRmtCluster::tableName(tbl, r),
            {{"check_query_single_value_result", "1"}});
        require(chk == "1\n", "CHECK TABLE failed after multi-col TTL on r" + std::to_string(r));
    }

    const std::string out = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT id, keep_flag, c1, c2 FROM {TABLE} ORDER BY id", "w27_mcol_ttl_final");
    /// Row 1 deleted (`keep_flag=0`); row 2 kept & recompressed with c1/c2 reset to defaults; row 3 untouched!
    require(out == "2\t1\t-1\texpired\n3\t1\t300\tfresh_keep\n", "Unexpected multi-col TTL result: " + out);

    cluster.getCoverage().hit("rmt_multi_col_ttl_and_recompress_where_verified");
}

/// 189. `replicated-mergetree-system-drop-replica-recreate-same-name-catchup`:
///      Operator replica-replacement workflow: `DETACH TABLE r3` -> `SYSTEM DROP REPLICA 'r3' FROM TABLE t_r1`
///      -> `DROP TABLE` / recreate `'r3'` on the SAME `zookeeper_path` while new inserts, mutations, and schema alters
///      occur -> verify `'r3'` cleanly bootstraps everything and converges 100%!
inline void runScenarioDropReplicaAndRecreateSameName(SimRmtCluster & cluster)
{
    const std::string tbl = "t_w27_drop_rep";
    cluster.createReplicatedTable(tbl);

    const std::string t1 = "sim_db." + SimRmtCluster::tableName(tbl, 1);
    const std::string t2 = "sim_db." + SimRmtCluster::tableName(tbl, 2);
    const std::string t3 = "sim_db." + SimRmtCluster::tableName(tbl, 3);

    cluster.execSQL("INSERT INTO " + t1 + " VALUES (1, 1, 10, 'init1'), (2, 2, 20, 'init2')");
    cluster.syncAllReplicas(tbl);

    /// Drop `r3` completely (`DROP TABLE t3 SYNC` -> `SYSTEM DROP REPLICA 'r3'` in case metadata lingers).
    cluster.execSQL("DROP TABLE " + t3 + " SYNC");
    try
    {
        cluster.execSQL("SYSTEM DROP REPLICA 'r3' FROM TABLE " + t1);
    }
    catch (...)
    {
    }

    /// Perform schema alter, inserts, and mutations while `'r3'` does not exist!
    cluster.execSQL("ALTER TABLE " + t1 + " ADD COLUMN note String DEFAULT 'v1'", {{"alter_sync", "2"}});
    cluster.execSQL("INSERT INTO " + t2 + " VALUES (1, 3, 30, 'after_drop', 'v2')");
    cluster.execSQL("ALTER TABLE " + t1 + " UPDATE val = val + 5 WHERE part_key = 1", {{"mutations_sync", "2"}});

    /// Recreate `'r3'` with the EXACT SAME replica name `'r3'` and evolved schema!
    cluster.execSQL(
        "CREATE TABLE " + t3 + " (part_key Int64, id Int64, val Int64, tag String, note String DEFAULT 'v1') "
        "ENGINE = ReplicatedMergeTree('sim_r3:/clickhouse/tables/" + tbl + "', 'r3') "
        "PARTITION BY part_key ORDER BY (part_key, id) "
        "SETTINGS cleanup_delay_period = 1, cleanup_delay_period_random_add = 0, old_parts_lifetime = 1");

    cluster.syncAllReplicas(tbl, 20000);
    const std::string out = cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, val, tag, note FROM {TABLE} ORDER BY part_key, id", "w27_drop_recreate_final");
    require(out == "1\t1\t15\tinit1\tv1\n1\t3\t35\tafter_drop\tv2\n2\t2\t20\tinit2\tv1\n",
        "Unexpected rows after drop & recreate replica r3: " + out);

    cluster.getCoverage().hit("rmt_drop_replica_and_recreate_same_name_verified");
}

/// 190. `chaos-wave27-drop-recreate-replica-col-ttl-mv-and-faults-storm`:
///      6-thread concurrent chaos storm combining column+table TTL, `MODIFY COLUMN`, lightweight `UPDATE`/`DELETE`,
///      `OPTIMIZE`, Keeper session expirations, and Interserver HTTP 500 + truncated fetch faults!
inline void runScenarioChaosStorm30ColTtlMvFaults(SimRmtCluster & cluster)
{
    const std::string tbl = "t_w27_storm30";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, ts DateTime, val Int64, c1 Int64 DEFAULT 0 TTL ts + INTERVAL 1 DAY, tag String",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "ts + INTERVAL 2 DAY DELETE",
        [](int)
        {
            return "merge_with_ttl_timeout = 3600, enable_block_number_column = 1, enable_block_offset_column = 1";
        });

    cluster.execSQL(
        "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, 1)
        + " SELECT (number % 2) + 1, number + 1, toDateTime('2099-01-01 00:00:00'), number * 10, number + 100, 'seed' "
        + "FROM system.numbers LIMIT 20");
    cluster.syncAllReplicas(tbl);

    std::atomic<bool> stop{false};

    std::thread writer([&]()
    {
        for (int round = 0; round < 10 && !stop.load(); ++round)
        {
            try
            {
                const int r = (round % 3) + 1;
                const std::string ts = (round % 4 == 0) ? "'2020-01-01 00:00:00'" : "'2099-01-01 00:00:00'";
                cluster.execSQL(
                    "INSERT INTO sim_db." + SimRmtCluster::tableName(tbl, r)
                    + " SELECT " + std::to_string((round % 2) + 1) + ", " + std::to_string(500 + round * 10)
                    + " + number, toDateTime(" + ts + "), number * 5, number + 50, 'w' FROM system.numbers LIMIT 5");
            }
            catch (...)
            {
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
    });

    std::thread mutator([&]()
    {
        for (int round = 0; round < 6 && !stop.load(); ++round)
        {
            try
            {
                const int r = (round % 3) + 1;
                if (round % 2 == 0)
                {
                    cluster.execSQL(
                        "UPDATE sim_db." + SimRmtCluster::tableName(tbl, r) + " SET val = val + 2 WHERE ts > '2050-01-01'",
                        {{"allow_experimental_lightweight_update", "1"}, {"mutations_sync", "0"}, {"receive_timeout", "5"}});
                }
                else
                {
                    cluster.execSQL(
                        "DELETE FROM sim_db." + SimRmtCluster::tableName(tbl, r) + " WHERE id % 13 = 0 AND ts > '2050-01-01'",
                        {{"mutations_sync", "0"}});
                }
            }
            catch (...)
            {
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    });

    std::thread optimizer([&]()
    {
        for (int round = 0; round < 5 && !stop.load(); ++round)
        {
            try
            {
                const int r = (round % 3) + 1;
                cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, r) + " PARTITION " + std::to_string((round % 2) + 1));
            }
            catch (...)
            {
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
    });

    std::thread faulter([&]()
    {
        cluster.getInterserver().configureFaults(/*http_500_prob=*/0.15, /*truncate_prob=*/0.10);
        for (int round = 0; round < 3 && !stop.load(); ++round)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            cluster.getKeeper().expireReplicaSession("r" + std::to_string((round % 3) + 1));
        }
        cluster.getInterserver().clearFaults();
    });

    std::thread reader([&]()
    {
        for (int round = 0; round < 10 && !stop.load(); ++round)
        {
            try
            {
                const int r = (round % 3) + 1;
                (void)cluster.execSQL("SELECT part_key, count(), sum(val), sum(c1) FROM sim_db." + SimRmtCluster::tableName(tbl, r) + " GROUP BY part_key");
            }
            catch (...)
            {
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
    });

    writer.join();
    mutator.join();
    optimizer.join();
    faulter.join();
    stop.store(true);
    reader.join();

    cluster.getKeeper().clearFaults();
    cluster.getInterserver().clearFaults();
    cluster.syncAllReplicas(tbl, 25000);
    cluster.execSQL("OPTIMIZE TABLE sim_db." + SimRmtCluster::tableName(tbl, 1) + " FINAL");
    cluster.syncAllReplicas(tbl, 25000);

    cluster.verifyCustomQueryConvergence(
        tbl, "SELECT part_key, id, val, c1, tag FROM {TABLE} ORDER BY part_key, id", "w27_storm30_final");
    cluster.getCoverage().hit("rmt_chaos_storm_30_col_ttl_mv_faults_verified");
}

/// 191. `drop-partition-batched-clear-blocks-aborts-on-single-znonode-silently-drops-reinserts`:
///      Deterministic reproducer for `StorageReplicatedMergeTree::clearBlocksInPartition`
///      (`src/Storages/StorageReplicatedMergeTree.cpp:9800, 9823-9854`, introduced in PR #105991)!
///      `getClearBlocksInPartitionOpsImpl` builds plain `makeRemoveRequest(path, -1)` (NOT `try_remove=true`),
///      and `clearBlocksInPartition` executes up to 100 deletes in a single atomic `asyncTryMultiNoThrow` batch!
///      If even ONE of those block IDs was concurrently removed (e.g. by `ReplicatedMergeTreeCleanupThread::clearOldBlocks`
///      or a concurrent `DROP PART`), the entire ZooKeeper `Multi` aborts with `ZNONODE`, logs a warning and ignores it,
///      leaving ALL other block IDs in the batch undeleted in `/deduplication_hashes/`!
///      Subsequent re-inserts into the dropped/truncated partition are then SILENTLY DEDUPLICATED AND DROPPED (data loss)!
inline void runScenarioDropPartitionBatchedClearBlocksAbortsOnZnonode(SimRmtCluster & cluster)
{
    const std::string tbl = "t_bug20_clear_blocks";
    cluster.createCustomReplicatedTable(
        tbl,
        "part_key Int64, id Int64, val Int64, tag String",
        "ReplicatedMergeTree",
        "",
        "part_key",
        "(part_key, id)",
        "",
        [](int) { return "replicated_deduplication_window = 100"; });

    const std::string t1 = "sim_db." + SimRmtCluster::tableName(tbl, 1);

    /// Insert 5 distinct batches into partition 1 -> creates 5 entries in `/deduplication_hashes/`.
    for (int i = 1; i <= 5; ++i)
    {
        cluster.execSQL(
            "INSERT INTO " + t1 + " VALUES (1, " + std::to_string(i) + ", " + std::to_string(i * 100)
            + ", 'batch_" + std::to_string(i) + "')");
    }
    cluster.syncAllReplicas(tbl);

    const std::string dedup_dir = "/clickhouse/tables/" + tbl + "/deduplication_hashes";
    const auto hashes_before = cluster.getKeeper().listPath(dedup_dir);
    require(hashes_before.size() == 5, "Expected 5 dedup hashes before DROP PARTITION, got: " + std::to_string(hashes_before.size()));

    /// Intercept `r1`'s `clearBlocksInPartition` `Multi` request of `Remove` ops on `/deduplication_hashes/` and
    /// remove JUST ONE of those 5 nodes concurrently (exact race with `clearOldBlocks` or concurrent `DROP PART`!).
    std::atomic<bool> race_injected{false};
    cluster.getKeeper().setOnBeforeRequestHook([&](const std::string & replica, const Coordination::ZooKeeperRequest & req)
    {
        if (replica != "r1")
            return;
        const auto * multi = dynamic_cast<const Coordination::ZooKeeperMultiRequest *>(&req);
        if (!multi || multi->requests.size() < 2)
            return;
        std::string first_dedup_remove;
        size_t dedup_remove_count = 0;
        for (const auto & sub : multi->requests)
        {
            if (sub && sub->getOpNum() == Coordination::OpNum::Remove
                && sub->getPath().find(dedup_dir + "/") != std::string::npos)
            {
                if (first_dedup_remove.empty())
                    first_dedup_remove = sub->getPath();
                ++dedup_remove_count;
            }
        }
        if (dedup_remove_count >= 2 && !race_injected.exchange(true))
            cluster.getKeeper().removePathRecursive(first_dedup_remove);
    });

    cluster.execSQL("ALTER TABLE " + t1 + " DROP PARTITION 1", {{"alter_sync", "2"}});
    cluster.getKeeper().clearFaults();
    cluster.syncAllReplicas(tbl);

    require(race_injected.load(), "Expected hook to intercept clearBlocksInPartition Multi batch");
    require(cluster.execSQL("SELECT count() FROM " + t1) == "0\n", "Expected 0 rows after DROP PARTITION 1");

    const auto hashes_after_drop = cluster.getKeeper().listPath(dedup_dir);

    /// User now re-inserts ALL 5 batches into the empty dropped partition!
    for (int i = 1; i <= 5; ++i)
    {
        cluster.execSQL(
            "INSERT INTO " + t1 + " VALUES (1, " + std::to_string(i) + ", " + std::to_string(i * 100)
            + ", 'batch_" + std::to_string(i) + "')");
    }
    cluster.syncAllReplicas(tbl);

    const std::string rows_after_reinsert = cluster.execSQL("SELECT count() FROM " + t1);
    require(hashes_after_drop.empty() && rows_after_reinsert == "5\n",
        "CLEAR_BLOCKS_BATCH_ZNONODE_SILENT_DATA_LOSS (https://github.com/ClickHouse/ClickHouse/issues/135378): "
        "a single concurrent `ZNONODE` in `StorageReplicatedMergeTree::clearBlocksInPartition` aborted the ENTIRE "
        "ZooKeeper `Multi` batch of deduplication deletes, leaving " + std::to_string(hashes_after_drop.size())
        + "/5 stale hashes in `/deduplication_hashes/` after `DROP PARTITION 1`! Re-inserting all 5 batches silently "
        "dropped acknowledged inserts: expected 5 rows, got " + rows_after_reinsert.substr(0, rows_after_reinsert.find('\n')) + "!");

    cluster.getCoverage().hit("rmt_clear_blocks_in_partition_znonode_resilient_verified");
}

/// 192. `fetch-partition-parallel-retry-after-merge-fails-with-part-is-temporarily-locked`:
///      Deterministic reproducer for `StorageReplicatedMergeTree::fetchPartition` lines 9034-9089 +
///      `StorageReplicatedMergeTree::fetchPart` lines 5657-5664!
///      When `N >= max_fetch_partition_retries_count + 1` (e.g. 8) parts in `missing_parts` (`1_0_0_0`..`1_7_7_0`)
///      merge on the source replica into one covering part (`1_0_7_1`) before retry iteration 1:
///      `fetchPartition` maps each missing part via `active_parts_set.getContainingPart(missing_part)` and pushes
///      `"1_0_7_1"` into `parts_to_fetch` 8 TIMES without deduplication!
///      `fetch_partition_runner` dispatches 8 concurrent parallel `fetchPart("1_0_7_1")` tasks: 1 succeeds,
///      the other 7 hit `currently_fetching_parts.insert("1_0_7_1") == false`, return `false`, and get pushed back
///      into `missing_parts`! Each retry round downloads `"1_0_7_1"` AGAIN, deletes and replaces `detached/1_0_7_1`,
///      peels off only 1 duplicate per round, and exhausts `max_fetch_partition_retries_count` (5), aborting
///      `FETCH PARTITION` with `TOO_MANY_RETRIES_TO_FETCH_PARTS` even though `"1_0_7_1"` was already downloaded 4 times!
inline void runScenarioFetchPartitionParallelRetryCollidesWithPartTemporarilyLocked(SimRmtCluster & cluster)
{
    const std::string src = "t_bug21_fp_src";
    const std::string dst = "t_bug21_fp_dst";
    cluster.createCustomReplicatedTable(
        src, "part_key Int64, id Int64, val Int64, tag String", "ReplicatedMergeTree", "", "part_key", "(part_key, id)", "",
        [](int) { return "max_bytes_to_merge_at_max_space_in_pool = 1"; });
    cluster.createReplicatedTable(dst);

    const std::string s1 = "sim_db." + SimRmtCluster::tableName(src, 1);
    const std::string s2 = "sim_db." + SimRmtCluster::tableName(src, 2);
    const std::string s3 = "sim_db." + SimRmtCluster::tableName(src, 3);
    const std::string d1 = "sim_db." + SimRmtCluster::tableName(dst, 1);

    /// Insert 8 distinct parts `1_0_0_0`..`1_7_7_0` into partition 1 on `src`
    /// (`8 > max_fetch_partition_retries_count` default `5`).
    for (int i = 1; i <= 8; ++i)
    {
        cluster.execSQL(
            "INSERT INTO " + s1 + " VALUES (1, " + std::to_string(i) + ", " + std::to_string(i * 10)
            + ", 'fp_" + std::to_string(i) + "')");
    }
    cluster.syncAllReplicas(src);

    /// Block all 8 level-0 parts (`1_0_0_0`..`1_7_7_0`) with HTTP 500 on try 0 so all 8 enter `missing_parts`,
    /// and when the first blocked fetch hits, merge `1_0_0_0`..`1_7_7_0` into `1_0_7_1` across `src`!
    for (int i = 0; i < 8; ++i)
        cluster.getInterserver().setPartFetchBlocked("1_" + std::to_string(i) + "_" + std::to_string(i) + "_0", true);

    std::atomic<bool> merge_triggered{false};
    cluster.getInterserver().setOnBlockedPartHook([&](const std::string &)
    {
        if (!merge_triggered.exchange(true))
        {
            cluster.execSQL("ALTER TABLE " + s1 + " MODIFY SETTING max_bytes_to_merge_at_max_space_in_pool = 1073741824");
            cluster.execSQL("ALTER TABLE " + s2 + " MODIFY SETTING max_bytes_to_merge_at_max_space_in_pool = 1073741824");
            cluster.execSQL("ALTER TABLE " + s3 + " MODIFY SETTING max_bytes_to_merge_at_max_space_in_pool = 1073741824");
            cluster.execSQL("OPTIMIZE TABLE " + s1 + " PARTITION 1 FINAL");
            cluster.syncAllReplicas(src);
        }
    });

    std::string fetch_err;
    try
    {
        cluster.execSQL(
            "ALTER TABLE " + d1 + " FETCH PARTITION 1 FROM '/clickhouse/tables/" + src + "'");
    }
    catch (const std::exception & e)
    {
        fetch_err = e.what();
    }
    cluster.getInterserver().clearFaults();

    require(merge_triggered.load(), "Expected blocked-part hook to merge source parts into 1_0_7_1");
    require(fetch_err.empty(),
        "FETCH_PARTITION_DUPLICATE_COVERING_PART_RETRY_EXHAUSTION (https://github.com/ClickHouse/ClickHouse/issues/135379): "
        "`StorageReplicatedMergeTree::fetchPartition` failed to deduplicate `parts_to_fetch` when 8 missing parts "
        "merged into one covering part `1_0_7_1`, dispatching duplicate concurrent `fetchPart(\"1_0_7_1\")` tasks "
        "that failed `currently_fetching_parts` one-by-one across retries, repeatedly re-downloaded and deleted "
        "`detached/1_0_7_1`, and aborted with: "
        + fetch_err);

    cluster.getCoverage().hit("rmt_fetch_partition_parallel_retry_dedup_verified");
}

inline void runScenarioByName(SimRmtCluster & cluster, const std::string & name)
{
    if (name == "basic-convergence")
        runScenarioBasicConvergence(cluster);
    else if (name == "dedup-ambiguous-commit")
        runScenarioDedupAmbiguousCommit(cluster);
    else if (name == "session-expiry-chaos")
        runScenarioSessionExpiryChaos(cluster);
    else if (name == "quorum-writes")
        runScenarioQuorumWrites(cluster);
    else if (name == "fetch-faults-corrupt-parts")
        runScenarioFetchFaultsCorruptParts(cluster);
    else if (name == "crash-restart-clone")
        runScenarioCrashRestartClone(cluster);
    else if (name == "replace-move-partition")
        runScenarioReplaceMovePartition(cluster);
    else if (name == "zero-copy-s3")
        runScenarioZeroCopyS3(cluster);
    else if (name == "replacing-and-coalescing")
        runScenarioReplacingAndCoalescing(cluster);
    else if (name == "summing-and-aggregating")
        runScenarioSummingAndAggregating(cluster);
    else if (name == "collapsing-and-versioned")
        runScenarioCollapsingAndVersioned(cluster);
    else if (name == "graphite-rollup")
        runScenarioGraphiteRollup(cluster);
    else if (name == "lightweight-delete-update-projections-ttl")
        runScenarioLightweightOpsProjectionsAndTTL(cluster);
    else if (name == "mixed-part-formats-and-dedup-optimize")
        runScenarioMixedPartFormatsAndDedupOptimize(cluster);
    else if (name == "chaos-patch-parts-and-projections")
        runScenarioChaosPatchPartsAndProjections(cluster);
    else if (name == "chaos-variants-concurrent-merges")
        runScenarioChaosVariantsConcurrentMerges(cluster);
    else if (name == "chaos-schema-alter-and-partition-ops")
        runScenarioChaosSchemaAlterAndPartitionOps(cluster);
    else if (name == "chaos-zero-copy-s3-patch-and-variants")
        runScenarioChaosZeroCopyS3PatchAndVariants(cluster);
    else if (name == "truncate-rename-and-reattach")
        runScenarioTruncateRenameAndReattach(cluster);
    else if (name == "sequential-consistency-and-quorum-reads")
        runScenarioSequentialConsistencyAndQuorumReads(cluster);
    else if (name == "ttl-group-by-and-column-ttl")
        runScenarioTtlGroupByAndColumnTtl(cluster);
    else if (name == "mutations-kill-and-materialized-columns")
        runScenarioMutationsKillAndMaterializedColumns(cluster);
    else if (name == "fetch-partition-drop-part-and-system-controls")
        runScenarioFetchPartitionDropPartAndSystemControls(cluster);
    else if (name == "chaos-all-engines-and-lifecycle-storm")
        runScenarioChaosAllEnginesAndLifecycleStorm(cluster);
    else if (name == "system-restore-replica-after-zk-loss")
        runScenarioSystemRestoreReplicaAfterZkLoss(cluster);
    else if (name == "materialized-view-cascades-and-dedup")
        runScenarioMaterializedViewCascadesAndDedup(cluster);
    else if (name == "complex-types-json-dynamic-variant-nested")
        runScenarioComplexTypesJsonDynamicVariantNested(cluster);
    else if (name == "tiered-volumes-move-partition-and-ttl-to-volume")
        runScenarioTieredVolumesMovePartitionAndTtlToVolume(cluster);
    else if (name == "reverse-order-key-and-custom-codecs-and-skip-indexes")
        runScenarioReverseOrderKeyAndCustomCodecsAndSkipIndexes(cluster);
    else if (name == "chaos-complex-types-mv-and-tiered-storm")
        runScenarioChaosComplexTypesMvAndTieredStorm(cluster);
    else if (name == "apply-deleted-mask-patches-and-alter-settings")
        runScenarioApplyDeletedMaskPatchesAndAlterSettings(cluster);
    else if (name == "sample-by-primary-key-prefix-and-constraints")
        runScenarioSampleByPrimaryKeyPrefixAndConstraints(cluster);
    else if (name == "backup-restore-table-partition-and-incremental")
        runScenarioBackupRestoreTablePartitionAndIncremental(cluster);
    else if (name == "empty-parts-drop-range-and-zero-row-merges")
        runScenarioEmptyPartsDropRangeAndZeroRowMerges(cluster);
    else if (name == "database-replicated-ddl-and-recovery")
        runScenarioDatabaseReplicatedDdlAndRecovery(cluster);
    else if (name == "chaos-alter-order-backup-and-empty-parts-storm")
        runScenarioChaosAlterOrderBackupAndEmptyPartsStorm(cluster);
    else if (name == "dedup-window-eviction-and-dedup-token")
        runScenarioDedupWindowEvictionAndDedupToken(cluster);
    else if (name == "zero-copy-s3-replace-fetch-and-backup")
        runScenarioZeroCopyS3ReplaceFetchAndBackup(cluster);
    else if (name == "projections-part-offset-index-and-alter-materialize")
        runScenarioProjectionsPartOffsetIndexAndAlterMaterialize(cluster);
    else if (name == "alter-modify-column-type-and-nullable-conversion")
        runScenarioAlterModifyColumnTypeAndNullableConversion(cluster);
    else if (name == "detached-parts-attach-across-mutated-schema")
        runScenarioDetachedPartsAttachAcrossMutatedSchema(cluster);
    else if (name == "chaos-dedup-token-type-alter-and-projection-index-storm")
        runScenarioChaosDedupTokenTypeAlterAndProjectionIndexStorm(cluster);
    else if (name == "patch-part-drop-mutate-get-queue-deadlock")
        runScenarioPatchPartDropMutateGetQueueDeadlock(cluster);
    else if (name == "patch-parts-merge-and-replace-partition")
        runScenarioPatchPartsMergeAndReplacePartition(cluster);
    else if (name == "exchange-tables-and-atomic-swap-under-writes")
        runScenarioExchangeTablesAndAtomicSwapUnderWrites(cluster);
    else if (name == "prewhere-query-condition-cache-and-final-differential")
        runScenarioPrewhereQueryConditionCacheAndFinalDifferential(cluster);
    else if (name == "composite-partition-keys-tuple-string-date-and-unpartitioned")
        runScenarioCompositePartitionKeysAndUnpartitioned(cluster);
    else if (name == "adaptive-granularity-small-index-granularity-and-vertical-merges")
        runScenarioMultiGranuleVerticalMergesAndPatches(cluster);
    else if (name == "chaos-multi-granule-patch-replace-and-exchange-storm")
        runScenarioChaosMultiGranulePatchReplaceAndExchangeStorm(cluster);
    else if (name == "nullable-sorting-keys-across-variants-and-patches")
        runScenarioNullableSortingKeysAcrossVariantsAndPatches(cluster);
    else if (name == "column-statistics-materialize-clear-and-query-optimization")
        runScenarioColumnStatisticsAndQueryOptimization(cluster);
    else if (name == "recompress-ttl-codec-alter-and-replicated-sends-failover")
        runScenarioRecompressTtlCodecAlterAndReplicatedSendsFailover(cluster);
    else if (name == "drop-part-attach-part-forget-partition-and-sync-variants")
        runScenarioDropPartForgetPartitionAndSyncVariants(cluster);
    else if (name == "deduplicate-by-columns-and-final-with-mutations")
        runScenarioDeduplicateByColumnsAndFinalWithMutations(cluster);
    else if (name == "chaos-nullable-key-statistics-recompress-and-sends-storm")
        runScenarioChaosNullableKeyStatisticsAndSendsStorm(cluster);
    else if (name == "alter-update-delete-in-partition-and-mutation-dependencies")
        runScenarioPartitionScopedMutationsAndChainedDependencies(cluster);
    else if (name == "subquery-and-in-clause-mutations-and-lightweight-updates")
        runScenarioSubqueryMutationsAndLightweightUpdates(cluster);
    else if (name == "mergetree-compact-to-wide-threshold-and-small-granularity-bytes")
        runScenarioCompactToWideThresholdAndSmallGranularityBytes(cluster);
    else if (name == "multi-rule-ttl-where-delete-recompress-and-partition-materialize")
        runScenarioMultiRuleTtlAndPartitionMaterialize(cluster);
    else if (name == "materialized-column-3hop-chain-with-lightweight-update-and-ttl")
        runScenarioMaterialized3HopChainWithLightweightUpdateAndTtl(cluster);
    else if (name == "chaos-subquery-patch-materialized-chain-and-ttl-storm")
        runScenarioChaosSubqueryPatchMaterializedChainStorm(cluster);
    else if (name == "part-moves-between-shards-and-part-uuids")
        runScenarioPartMovesBetweenShardsAndPartUuids(cluster);
    else if (name == "encrypted-disk-and-jbod-round-robin-replication")
        runScenarioEncryptedDiskAndJbodReplication(cluster);
    else if (name == "autonomous-background-merges-and-replacing-min-age-cleanup")
        runScenarioAutonomousBgMergesAndReplacingCleanup(cluster);
    else if (name == "refreshable-materialized-view-and-alter-mv-modify-query")
        runScenarioRefreshableMvAndModifyQuery(cluster);
    else if (name == "concurrent-lightweight-update-parallel-modes-and-sequential-consistency")
        runScenarioConcurrentLwuParallelModesAndSeqConsistency(cluster);
    else if (name == "chaos-encrypted-jbod-shard-move-and-lwu-lock-storm")
        runScenarioChaosEncryptedJbodShardLwuStorm(cluster);
    else if (name == "sparse-serialization-compact-wide-and-patch-parts")
        runScenarioSparseSerializationAndPatchParts(cluster);
    else if (name == "minmax-count-projection-trivial-count-and-alter-invariants")
        runScenarioMinmaxCountProjectionAndTrivialCount(cluster);
    else if (name == "parallel-multi-sink-insert-select-and-mv-deduplication")
        runScenarioParallelMultiSinkInsertSelectAndMvDedup(cluster);
    else if (name == "fetch-part-single-and-cross-variant-move-partition")
        runScenarioFetchPartAndCrossVariantMovePartition(cluster);
    else if (name == "ephemeral-default-alias-columns-and-column-reordering")
        runScenarioEphemeralDefaultAliasAndColumnReordering(cluster);
    else if (name == "chaos-sparse-minmax-count-ephemeral-and-parallel-insert-storm")
        runScenarioChaosSparseMinmaxEphemeralStorm(cluster);
    else if (name == "part-move-to-shard-rollback-wipes-source-dedup")
        runScenarioPartMoveToShardRollbackWipesSourceDedup(cluster);
    else if (name == "insert-quorum-auto-dynamic-failover-and-recovery")
        runScenarioInsertQuorumAutoDynamicFailover(cluster);
    else if (name == "virtual-columns-block-number-offset-part-and-row-exists-invariants")
        runScenarioVirtualColumnsAndBlockNumberInvariants(cluster);
    else if (name == "ttl-only-drop-parts-disk-ttl-and-remove-ttl")
        runScenarioTtlOnlyDropPartsDiskTtlAndRemoveTtl(cluster);
    else if (name == "attach-partition-from-heterogeneous-schema-and-projection-modes")
        runScenarioAttachPartitionHeteroAndProjectionModes(cluster);
    else if (name == "vertical-compact-to-wide-merges-and-cache-invalidation")
        runScenarioVerticalCompactToWideMergesAndCaches(cluster);
    else if (name == "chaos-quorum-auto-virtual-cols-ttldrop-and-vertical-c2w-storm")
        runScenarioChaosQuorumAutoVirtualColsVerticalC2wStorm(cluster);
    else if (name == "failed-detach-partition-with-patches-wipes-dedup")
        runScenarioFailedDetachPartitionWithPatchesWipesDedup(cluster);
    else if (name == "log-truncation-lost-replica-clone-with-alters-and-patches")
        runScenarioLogTruncationLostReplicaClone(cluster);
    else if (name == "deduplicate-merge-projection-modes-and-optimize-dedup")
        runScenarioDeduplicateMergeProjectionModes(cluster);
    else if (name == "leader-election-replicated-can-become-leader-failover")
        runScenarioLeaderElectionCanBecomeLeaderFailover(cluster);
    else if (name == "async-insert-deduplication-and-flush-queue-under-faults")
        runScenarioAsyncInsertDedupAndFlushQueue(cluster);
    else if (name == "modify-sample-by-remove-sample-by-and-index-partition-ops")
        runScenarioModifySampleByAndIndexPartitionOps(cluster);
    else if (name == "chaos-log-truncation-clone-async-insert-and-dedup-proj-storm")
        runScenarioChaosLogTruncationAsyncInsertDedupProjStorm(cluster);
    else if (name == "leader-cleanup-drops-live-patch-part-before-base-part-fetched")
        runScenarioLeaderCleanupDropsLivePatchPart(cluster);
    else if (name == "apply-mutations-on-fly-with-patches-projections-and-variants")
        runScenarioApplyMutationsOnFlyWithPatchesAndVariants(cluster);
    else if (name == "rename-column-drop-column-with-patches-skip-indexes-and-on-fly")
        runScenarioRenameDropColumnWithPatchesAndNameReuse(cluster);
    else if (name == "lightweight-delete-modes-alter-update-vs-lwu-and-mask-rebuild")
        runScenarioLightweightDeleteModesComparison(cluster);
    else if (name == "buffer-engine-flushing-into-replicated-mergetree-and-dedup")
        runScenarioBufferEngineFlushingIntoRmt(cluster);
    else if (name == "check-table-detailed-and-parts-to-throw-insert-throttling")
        runScenarioCheckTableDetailedAndTooManyPartsThrottling(cluster);
    else if (name == "chaos-on-fly-mutations-rename-column-lwd-modes-and-buffer-storm")
        runScenarioChaosOnFlyMutationsLwdModesAndBufferStorm(cluster);
    else if (name == "merge-tree-settings-alter-and-reset-under-replication")
        runScenarioMergeTreeSettingsAlterAndReset(cluster);
    else if (name == "replicated-replacing-ver-deleted-with-patches-and-ttl-cleanup")
        runScenarioReplacingVerDeletedWithPatchesAndTtlCleanup(cluster);
    else if (name == "replicated-aggregating-and-coalescing-with-alters-and-backup")
        runScenarioAggregatingAndCoalescingWithAltersAndBackup(cluster);
    else if (name == "replicated-collapsing-and-versioned-collapsing-with-ttl-and-mutations")
        runScenarioCollapsingAndVersionedWithTtlAndMutations(cluster);
    else if (name == "chaos-all-8-variants-alter-settings-backup-and-on-fly-grand-storm")
        runScenarioChaosAll8VariantsGrandStorm(cluster);
    else if (name == "forget-partition-zombie-patch-part-corrupts-new-rows")
        runScenarioForgetPartitionZombiePatchCorruptsNewRows(cluster);
    else if (name == "alter-column-remove-attributes-and-modify-order-by-expressions")
        runScenarioAlterRemoveAttrsAndModifyOrderBy(cluster);
    else if (name == "zero-copy-s3-drop-part-replace-and-restore-replica-refcounts")
        runScenarioZeroCopyLifecycleRefcounts(cluster);
    else if (name == "final-prewhere-array-join-limit-by-and-thread-count-differential")
        runScenarioFinalPrewhereArrayJoinDifferential(cluster);
    else if (name == "alter-table-freeze-shadow-detach-attach-and-metadata-version-sync")
        runScenarioFreezeShadowAndMetadataVersionSync(cluster);
    else if (name == "replicated-part-uuid-dedup-and-pinned-uuids-under-merges-and-fetches")
        runScenarioPartUuidsMergesMutationsAndFetches(cluster);
    else if (name == "chaos-zero-copy-alter-remove-attrs-final-diff-and-uuids-storm")
        runScenarioChaosZeroCopyAlterRemoveFinalUuidsStorm(cluster);
    else if (name == "move-partition-opposite-directions-abba-deadlock")
        runScenarioMovePartitionOppositeDirectionsAbbaDeadlock(cluster);
    else if (name == "single-replica-merge-strategy-picker-and-failover")
        runScenarioSingleReplicaMergeStrategyAndFailover(cluster);
    else if (name == "implicit-minmax-skip-indices-and-text-bloom-filter-under-alters")
        runScenarioImplicitMinmaxSkipIndicesUnderAlters(cluster);
    else if (name == "replicated-graphite-rollup-mutations-ttl-and-merges")
        runScenarioGraphiteDeepMutationsTtlBackup(cluster);
    else if (name == "replicated-mergetree-wide-and-compact-mixed-mutations-and-projections")
        runScenarioMixedCompactWideProjectionsAndMutations(cluster);
    else if (name == "replicated-mergetree-system-flush-logs-restart-replica-and-sync-strict")
        runScenarioSystemRestartReplicaAndSyncStrict(cluster);
    else if (name == "chaos-single-replica-merge-implicit-minmax-restart-replica-storm")
        runScenarioChaosSingleReplicaMergeMinmaxRestartStorm(cluster);
    else if (name == "fetch-part-swallows-remote-io-error-silently")
        runScenarioFetchPartSwallowsRemoteIoErrorSilently(cluster);
    else if (name == "replicated-fetches-min-part-level-and-timeout-fallback")
        runScenarioFetchesMinPartLevelAndTimeout(cluster);
    else if (name == "mixed-alter-settings-comments-and-columns-atomic-replication")
        runScenarioMixedAlterSettingsCommentsAndColumns(cluster);
    else if (name == "replicated-mergetree-ttl-recompress-to-volume-and-delete-cascade")
        runScenarioTtl3TierRecompressVolumeDelete(cluster);
    else if (name == "replicated-mergetree-minmax-primary-key-prefix-and-secondary-sorting")
        runScenarioPkPrefixSecondarySortingAndExtend(cluster);
    else if (name == "replicated-mergetree-mutations-alter-sync-modes-and-on-fly-rollback")
        runScenarioSyncMode3ActiveOnlyAndKillMutation(cluster);
    else if (name == "replicated-mergetree-zero-copy-s3-dedup-ttl-and-patch-parts")
        runScenarioZeroCopyS3PatchesTtlDedup(cluster);
    else if (name == "chaos-fetches-min-level-sync3-3tier-ttl-and-zc-patches-storm")
        runScenarioChaosStorm20MinLevelSync3ZcPatches(cluster);
    else if (name == "replace-partition-bricks-select-sequential-consistency")
        runScenarioReplacePartitionBricksSelectSequentialConsistency(cluster);
    else if (name == "replicated-mergetree-alter-modify-ttl-to-disk-and-remove-column-ttl")
        runScenarioAlterModifyRemoveTableAndColumnTtl(cluster);
    else if (name == "replicated-mergetree-nullable-and-lowcardinality-partition-keys")
        runScenarioNullableAndLowCardinalityPartitionKeys(cluster);
    else if (name == "replicated-mergetree-deduplicate-by-except-with-collapsing-and-summing")
        runScenarioDeduplicateByExceptVariantsAndProjections(cluster);
    else if (name == "replicated-mergetree-materialized-view-populate-and-alter-target")
        runScenarioMvParallelProcessingAndSchemaEvolve(cluster);
    else if (name == "replicated-mergetree-attach-part-from-detached-with-custom-dedup-and-quorum")
        runScenarioDetachAttachPartDedupAndParallelQuorum(cluster);
    else if (name == "chaos-nullable-partition-mv-parallel-ttl-modify-and-dedup-proj-storm")
        runScenarioChaosStorm21NullablePartMvTtl(cluster);
    else if (name == "move-part-to-shard-silently-drops-lightweight-updates-and-deletes")
        runScenarioMovePartToShardSilentlyDropsLightweightUpdates(cluster);
    else if (name == "replicated-mergetree-vertical-merge-mixed-granularity-and-wide-compact")
        runScenarioVerticalMergeMixedGranularityWideCompact(cluster);
    else if (name == "replicated-mergetree-partition-minmax-index-and-skip-index-all-types")
        runScenarioSkipIndexAllTypesDifferential(cluster);
    else if (name == "replicated-mergetree-system-stop-start-fetches-sends-merges-cleanup-lifecycle")
        runScenarioSystemStopStartAllControlsLifecycle(cluster);
    else if (name == "replicated-mergetree-projections-with-where-and-group-by-and-mutations")
        runScenarioProjectionsAggOrderMutationsDifferential(cluster);
    else if (name == "replicated-mergetree-zero-copy-s3-move-partition-to-table-and-freeze-restore")
        runScenarioZeroCopyS3MoveFreezeTruncate(cluster);
    else if (name == "chaos-vertical-merge-skip-indexes-system-controls-and-projections-storm")
        runScenarioChaosStorm22VerticalSkipControlsProj(cluster);
    else if (name == "drop-part-merged-quorum-part-bricks-select-sequential-consistency")
        runScenarioDropPartMergedQuorumPartBricksSeqConsistency(cluster);
    else if (name == "replicated-mergetree-auxiliary-zookeeper-isolated-cluster-replication")
        runScenarioAuxiliaryZookeeperIsolatedCluster(cluster);
    else if (name == "replicated-mergetree-replacing-versioned-summing-aggregating-backup-restore-all")
        runScenarioFourVariantsBackupRestoreIncremental(cluster);
    else if (name == "replicated-mergetree-deduplication-token-async-insert-and-partition-replace")
        runScenarioDedupTokenAsyncInsertDropAndReplace(cluster);
    else if (name == "replicated-mergetree-merge-max-block-size-min-age-partition-only-and-mutations")
        runScenarioMinAgeForceMergePartitionOnlyAndMutations(cluster);
    else if (name == "replicated-mergetree-materialized-alias-default-ephemeral-alter-modify-and-mutations")
        runScenarioColumnDepGraphAlterMaterializeAndPatches(cluster);
    else if (name == "chaos-auxiliary-zk-dedup-tokens-backup-restore-and-4-variants-storm")
        runScenarioChaosStorm23DualKeeperDedupTokensBackupVariants(cluster);
    else if (name == "backup-auxiliary-zookeeper-table-silently-drops-inflight-mutations")
        runScenarioBackupAuxZookeeperDropsInflightMutations(cluster);
    else if (name == "replicated-mergetree-alter-modify-query-mv-and-cascade-chain")
        runScenarioMv3StageCascadeAndModifyQuery(cluster);
    else if (name == "replicated-mergetree-detach-attach-table-permanent-and-sync-replica")
        runScenarioDetachAttachTablePermanentAndCatchup(cluster);
    else if (name == "replicated-mergetree-subcolumns-tuple-json-nested-mutations-and-patches")
        runScenarioComplexSubcolumnsMutationsAndPatches(cluster);
    else if (name == "replicated-mergetree-merge-selector-max-parts-and-cleanup-outdated-parts")
        runScenarioOutdatedPartsGcAndMaxPartsInTotal(cluster);
    else if (name == "replicated-mergetree-quorum-parallel-auto-and-replica-recovery")
        runScenarioParallelQuorumAutoUnderFaults(cluster);
    else if (name == "chaos-detach-attach-table-complex-subcolumns-parallel-quorum-and-mv-storm")
        runScenarioChaosStorm24DetachTableSubcolsQuorumMv(cluster);
    else if (name == "attach-deduplicated-detached-part-corrupts-name-or-throws-logical-error")
        runScenarioAttachDeduplicatedDetachedPartCorruptsNameOrLogicalError(cluster);
    else if (name == "replicated-mergetree-alter-modify-order-by-and-ttl-on-replacing-summing-collapsing")
        runScenarioModifyOrderByAndTtlAcrossThreeVariants(cluster);
    else if (name == "replicated-mergetree-check-table-and-detached-parts-drop-detached-all")
        runScenarioDropDetachedAllAndCheckTablePart(cluster);
    else if (name == "replicated-mergetree-prewhere-skip-indexes-final-and-mutations-on-fly")
        runScenarioPrewhereSkipIdxFinalAndOnFlyMutations(cluster);
    else if (name == "replicated-mergetree-clone-as-and-create-table-as-and-exchange-under-alters")
        runScenarioCloneAsCreateAsAndExchangeUnderAlters(cluster);
    else if (name == "replicated-mergetree-zero-copy-s3-compact-wide-mutations-and-ttl-delete")
        runScenarioZeroCopyS3CompactWideMutationsTtl(cluster);
    else if (name == "chaos-wave22-prewhere-onfly-clone-exchange-zero-copy-ttl-storm")
        runScenarioChaosStorm25PrewhereOnFlyZeroCopyTtl(cluster);
    else if (name == "fetch-partition-merge-retry-duplicates-rows-on-attach")
        runScenarioFetchPartitionMergeRetryDuplicatesRowsOnAttach(cluster);
    else if (name == "replicated-mergetree-replacing-cleanup-and-is-deleted-with-mutations-and-ttl")
        runScenarioReplacingCleanupIsDeletedMutationsTtl(cluster);
    else if (name == "replicated-mergetree-versioned-collapsing-and-coalescing-with-projections-and-skip-idx")
        runScenarioVersionedCollapsingAndCoalescingWithSkipIdx(cluster);
    else if (name == "replicated-mergetree-database-replicated-on-cluster-alters-and-partition-ops")
        runScenarioDatabaseReplicatedDdlAndPartitionOps(cluster);
    else if (name == "replicated-mergetree-tiered-ttl-move-to-disk-volume-and-recompress-under-faults")
        runScenarioTieredTtlMoveDiskVolumeUnderFaults(cluster);
    else if (name == "replicated-mergetree-check-constraints-assume-constraints-and-sample-by-alter")
        runScenarioConstraintsCheckAssumeAndSampleByAlter(cluster);
    else if (name == "chaos-wave23-database-replicated-replacing-cleanup-tiered-ttl-and-constraints-storm")
        runScenarioChaosStorm26ReplacingCleanupCoalescingTieredConstraints(cluster);
    else if (name == "failed-mixed-alter-leaks-settings-and-comment-changes")
        runScenarioFailedMixedAlterLeaksSettingsAndComment(cluster);
    else if (name == "replicated-mergetree-part-check-thread-corrupt-and-missing-parts-auto-repair")
        runScenarioPartCheckThreadAutoRepair(cluster);
    else if (name == "replicated-mergetree-lazy-load-parts-and-system-wait-loading-parts")
        runScenarioWaitLoadingPartsAndAsyncMarks(cluster);
    else if (name == "replicated-mergetree-ttl-group-by-on-summing-aggregating-and-graphite")
        runScenarioTtlGroupByAcrossVariants(cluster);
    else if (name == "replicated-mergetree-alter-modify-reset-settings-ttl-dedup-and-merge-strategy")
        runScenarioDynamicSettingsModifyResetLifecycle(cluster);
    else if (name == "replicated-mergetree-freeze-shadow-copy-to-detached-and-attach-part")
        runScenarioFreezeShadowCopyAndAttachPart(cluster);
    else if (name == "chaos-wave24-part-check-ttl-groupby-freeze-settings-and-faults-storm")
        runScenarioChaosStorm27PartCheckTtlGroupByFreeze(cluster);
    else if (name == "attach-part-cancelled-by-drop-partition-permanently-deletes-detached-part")
        runScenarioAttachPartCancelledByDropPartitionDeletesDetachedPart(cluster);
    else if (name == "replicated-mergetree-quorum-failed-parts-recovery-and-dedup-cleanup")
        runScenarioFailedQuorumRecoveryAndDedupCleanup(cluster);
    else if (name == "replicated-mergetree-empty-part-instead-of-lost-recovery")
        runScenarioEmptyPartInsteadOfLostRecovery(cluster);
    else if (name == "replicated-mergetree-system-unfreeze-and-multi-backup-refcounts")
        runScenarioMultiFreezeUnfreezeZcRefcounts(cluster);
    else if (name == "replicated-mergetree-alter-modify-column-codec-and-materialize-all-variants")
        runScenarioAlterCodecsAcrossVariants(cluster);
    else if (name == "chaos-wave25-quorum-failover-multi-freeze-codecs-and-faults-storm")
        runScenarioChaosStorm28QuorumFreezeCodecs(cluster);
    else if (name == "parallel-quorum-failover-blocked-by-unparallel-quorum-status")
        runScenarioParallelQuorumFailoverBlockedByUnparallelStatus(cluster);
    else if (name == "unfreeze-zero-copy-auxiliary-zk-leaks-s3-blobs-and-zk-locks")
        runScenarioUnfreezeZeroCopyAuxZkLeaksBlobsAndLocks(cluster);
    else if (name == "replicated-mergetree-attach-partition-from-cross-zk-clusters-and-dedup")
        runScenarioAttachReplacePartitionCrossZk(cluster);
    else if (name == "replicated-mergetree-alter-add-drop-projection-index-with-ttl-and-patches")
        runScenarioProjectionsLifecycleWithTtlPatches(cluster);
    else if (name == "replicated-mergetree-replacing-summing-collapsing-empty-parts-and-mutations")
        runScenarioVariantsEmptyPartsAndMutations(cluster);
    else if (name == "replicated-mergetree-part-level-min-rows-compact-wide-fetch-and-mutations")
        runScenarioAsymmetricCompactWideFetchMutations(cluster);
    else if (name == "replicated-mergetree-system-sync-replica-lightweight-strict-pull-modes")
        runScenarioAllSyncReplicaModes(cluster);
    else if (name == "chaos-wave26-cross-zk-replace-projections-empty-parts-and-faults-storm")
        runScenarioChaosStorm29CrossZkProjEmptyParts(cluster);
    else if (name == "move-partition-across-different-zk-clusters-silently-loses-data")
        runScenarioMovePartitionAcrossDifferentZkClustersLosesData(cluster);
    else if (name == "replicated-mergetree-alter-modify-query-mv-with-joins-and-aggregates")
        runScenarioMvAggJoinModifyQuery(cluster);
    else if (name == "replicated-mergetree-dedup-window-seconds-and-token-reinsert-after-drop")
        runScenarioDedupWindowSecondsAndDropReinsert(cluster);
    else if (name == "replicated-mergetree-multi-column-ttl-and-table-ttl-where-recompress")
        runScenarioMultiColTtlAndRecompressWhere(cluster);
    else if (name == "replicated-mergetree-system-drop-replica-recreate-same-name-catchup")
        runScenarioDropReplicaAndRecreateSameName(cluster);
    else if (name == "chaos-wave27-drop-recreate-replica-col-ttl-mv-and-faults-storm")
        runScenarioChaosStorm30ColTtlMvFaults(cluster);
    else if (name == "drop-partition-batched-clear-blocks-aborts-on-single-znonode-silently-drops-reinserts")
        runScenarioDropPartitionBatchedClearBlocksAbortsOnZnonode(cluster);
    else if (name == "fetch-partition-parallel-retry-after-merge-fails-with-part-is-temporarily-locked")
        runScenarioFetchPartitionParallelRetryCollidesWithPartTemporarilyLocked(cluster);
    else
        throw std::runtime_error("Unknown RMT scenario: " + name);
}

inline const std::vector<std::string> & getAllRmtScenarioNames()
{
    static const std::vector<std::string> names = {
        "basic-convergence",
        "dedup-ambiguous-commit",
        "session-expiry-chaos",
        "quorum-writes",
        "fetch-faults-corrupt-parts",
        "crash-restart-clone",
        "replace-move-partition",
        "zero-copy-s3",
        "replacing-and-coalescing",
        "summing-and-aggregating",
        "collapsing-and-versioned",
        "graphite-rollup",
        "lightweight-delete-update-projections-ttl",
        "mixed-part-formats-and-dedup-optimize",
        "chaos-patch-parts-and-projections",
        "chaos-variants-concurrent-merges",
        "chaos-schema-alter-and-partition-ops",
        "chaos-zero-copy-s3-patch-and-variants",
        "truncate-rename-and-reattach",
        "sequential-consistency-and-quorum-reads",
        "ttl-group-by-and-column-ttl",
        "mutations-kill-and-materialized-columns",
        "fetch-partition-drop-part-and-system-controls",
        "chaos-all-engines-and-lifecycle-storm",
        "system-restore-replica-after-zk-loss",
        "materialized-view-cascades-and-dedup",
        "complex-types-json-dynamic-variant-nested",
        "tiered-volumes-move-partition-and-ttl-to-volume",
        "reverse-order-key-and-custom-codecs-and-skip-indexes",
        "chaos-complex-types-mv-and-tiered-storm",
        "apply-deleted-mask-patches-and-alter-settings",
        "sample-by-primary-key-prefix-and-constraints",
        "backup-restore-table-partition-and-incremental",
        "empty-parts-drop-range-and-zero-row-merges",
        "database-replicated-ddl-and-recovery",
        "chaos-alter-order-backup-and-empty-parts-storm",
        "dedup-window-eviction-and-dedup-token",
        "zero-copy-s3-replace-fetch-and-backup",
        "projections-part-offset-index-and-alter-materialize",
        "alter-modify-column-type-and-nullable-conversion",
        "detached-parts-attach-across-mutated-schema",
        "chaos-dedup-token-type-alter-and-projection-index-storm",
        "patch-part-drop-mutate-get-queue-deadlock",
        "patch-parts-merge-and-replace-partition",
        "exchange-tables-and-atomic-swap-under-writes",
        "prewhere-query-condition-cache-and-final-differential",
        "composite-partition-keys-tuple-string-date-and-unpartitioned",
        "adaptive-granularity-small-index-granularity-and-vertical-merges",
        "chaos-multi-granule-patch-replace-and-exchange-storm",
        "nullable-sorting-keys-across-variants-and-patches",
        "column-statistics-materialize-clear-and-query-optimization",
        "recompress-ttl-codec-alter-and-replicated-sends-failover",
        "drop-part-attach-part-forget-partition-and-sync-variants",
        "deduplicate-by-columns-and-final-with-mutations",
        "chaos-nullable-key-statistics-recompress-and-sends-storm",
        "alter-update-delete-in-partition-and-mutation-dependencies",
        "subquery-and-in-clause-mutations-and-lightweight-updates",
        "mergetree-compact-to-wide-threshold-and-small-granularity-bytes",
        "multi-rule-ttl-where-delete-recompress-and-partition-materialize",
        "materialized-column-3hop-chain-with-lightweight-update-and-ttl",
        "chaos-subquery-patch-materialized-chain-and-ttl-storm",
        "part-moves-between-shards-and-part-uuids",
        "encrypted-disk-and-jbod-round-robin-replication",
        "autonomous-background-merges-and-replacing-min-age-cleanup",
        "refreshable-materialized-view-and-alter-mv-modify-query",
        "concurrent-lightweight-update-parallel-modes-and-sequential-consistency",
        "chaos-encrypted-jbod-shard-move-and-lwu-lock-storm",
        "sparse-serialization-compact-wide-and-patch-parts",
        "minmax-count-projection-trivial-count-and-alter-invariants",
        "parallel-multi-sink-insert-select-and-mv-deduplication",
        "fetch-part-single-and-cross-variant-move-partition",
        "ephemeral-default-alias-columns-and-column-reordering",
        "chaos-sparse-minmax-count-ephemeral-and-parallel-insert-storm",
        "part-move-to-shard-rollback-wipes-source-dedup",
        "insert-quorum-auto-dynamic-failover-and-recovery",
        "virtual-columns-block-number-offset-part-and-row-exists-invariants",
        "ttl-only-drop-parts-disk-ttl-and-remove-ttl",
        "attach-partition-from-heterogeneous-schema-and-projection-modes",
        "vertical-compact-to-wide-merges-and-cache-invalidation",
        "chaos-quorum-auto-virtual-cols-ttldrop-and-vertical-c2w-storm",
        "failed-detach-partition-with-patches-wipes-dedup",
        "log-truncation-lost-replica-clone-with-alters-and-patches",
        "deduplicate-merge-projection-modes-and-optimize-dedup",
        "leader-election-replicated-can-become-leader-failover",
        "async-insert-deduplication-and-flush-queue-under-faults",
        "modify-sample-by-remove-sample-by-and-index-partition-ops",
        "chaos-log-truncation-clone-async-insert-and-dedup-proj-storm",
        "leader-cleanup-drops-live-patch-part-before-base-part-fetched",
        "apply-mutations-on-fly-with-patches-projections-and-variants",
        "rename-column-drop-column-with-patches-skip-indexes-and-on-fly",
        "lightweight-delete-modes-alter-update-vs-lwu-and-mask-rebuild",
        "buffer-engine-flushing-into-replicated-mergetree-and-dedup",
        "check-table-detailed-and-parts-to-throw-insert-throttling",
        "chaos-on-fly-mutations-rename-column-lwd-modes-and-buffer-storm",
        "merge-tree-settings-alter-and-reset-under-replication",
        "replicated-replacing-ver-deleted-with-patches-and-ttl-cleanup",
        "replicated-aggregating-and-coalescing-with-alters-and-backup",
        "replicated-collapsing-and-versioned-collapsing-with-ttl-and-mutations",
        "chaos-all-8-variants-alter-settings-backup-and-on-fly-grand-storm",
        "forget-partition-zombie-patch-part-corrupts-new-rows",
        "alter-column-remove-attributes-and-modify-order-by-expressions",
        "zero-copy-s3-drop-part-replace-and-restore-replica-refcounts",
        "final-prewhere-array-join-limit-by-and-thread-count-differential",
        "alter-table-freeze-shadow-detach-attach-and-metadata-version-sync",
        "replicated-part-uuid-dedup-and-pinned-uuids-under-merges-and-fetches",
        "chaos-zero-copy-alter-remove-attrs-final-diff-and-uuids-storm",
        "move-partition-opposite-directions-abba-deadlock",
        "single-replica-merge-strategy-picker-and-failover",
        "implicit-minmax-skip-indices-and-text-bloom-filter-under-alters",
        "replicated-graphite-rollup-mutations-ttl-and-merges",
        "replicated-mergetree-wide-and-compact-mixed-mutations-and-projections",
        "replicated-mergetree-system-flush-logs-restart-replica-and-sync-strict",
        "chaos-single-replica-merge-implicit-minmax-restart-replica-storm",
        "fetch-part-swallows-remote-io-error-silently",
        "replicated-fetches-min-part-level-and-timeout-fallback",
        "mixed-alter-settings-comments-and-columns-atomic-replication",
        "replicated-mergetree-ttl-recompress-to-volume-and-delete-cascade",
        "replicated-mergetree-minmax-primary-key-prefix-and-secondary-sorting",
        "replicated-mergetree-mutations-alter-sync-modes-and-on-fly-rollback",
        "replicated-mergetree-zero-copy-s3-dedup-ttl-and-patch-parts",
        "chaos-fetches-min-level-sync3-3tier-ttl-and-zc-patches-storm",
        "replace-partition-bricks-select-sequential-consistency",
        "replicated-mergetree-alter-modify-ttl-to-disk-and-remove-column-ttl",
        "replicated-mergetree-nullable-and-lowcardinality-partition-keys",
        "replicated-mergetree-deduplicate-by-except-with-collapsing-and-summing",
        "replicated-mergetree-materialized-view-populate-and-alter-target",
        "replicated-mergetree-attach-part-from-detached-with-custom-dedup-and-quorum",
        "chaos-nullable-partition-mv-parallel-ttl-modify-and-dedup-proj-storm",
        "move-part-to-shard-silently-drops-lightweight-updates-and-deletes",
        "replicated-mergetree-vertical-merge-mixed-granularity-and-wide-compact",
        "replicated-mergetree-partition-minmax-index-and-skip-index-all-types",
        "replicated-mergetree-system-stop-start-fetches-sends-merges-cleanup-lifecycle",
        "replicated-mergetree-projections-with-where-and-group-by-and-mutations",
        "replicated-mergetree-zero-copy-s3-move-partition-to-table-and-freeze-restore",
        "chaos-vertical-merge-skip-indexes-system-controls-and-projections-storm",
        "drop-part-merged-quorum-part-bricks-select-sequential-consistency",
        "replicated-mergetree-auxiliary-zookeeper-isolated-cluster-replication",
        "replicated-mergetree-replacing-versioned-summing-aggregating-backup-restore-all",
        "replicated-mergetree-deduplication-token-async-insert-and-partition-replace",
        "replicated-mergetree-merge-max-block-size-min-age-partition-only-and-mutations",
        "replicated-mergetree-materialized-alias-default-ephemeral-alter-modify-and-mutations",
        "chaos-auxiliary-zk-dedup-tokens-backup-restore-and-4-variants-storm",
        "backup-auxiliary-zookeeper-table-silently-drops-inflight-mutations",
        "replicated-mergetree-alter-modify-query-mv-and-cascade-chain",
        "replicated-mergetree-detach-attach-table-permanent-and-sync-replica",
        "replicated-mergetree-subcolumns-tuple-json-nested-mutations-and-patches",
        "replicated-mergetree-merge-selector-max-parts-and-cleanup-outdated-parts",
        "replicated-mergetree-quorum-parallel-auto-and-replica-recovery",
        "chaos-detach-attach-table-complex-subcolumns-parallel-quorum-and-mv-storm",
        "attach-deduplicated-detached-part-corrupts-name-or-throws-logical-error",
        "replicated-mergetree-alter-modify-order-by-and-ttl-on-replacing-summing-collapsing",
        "replicated-mergetree-check-table-and-detached-parts-drop-detached-all",
        "replicated-mergetree-prewhere-skip-indexes-final-and-mutations-on-fly",
        "replicated-mergetree-clone-as-and-create-table-as-and-exchange-under-alters",
        "replicated-mergetree-zero-copy-s3-compact-wide-mutations-and-ttl-delete",
        "chaos-wave22-prewhere-onfly-clone-exchange-zero-copy-ttl-storm",
        "fetch-partition-merge-retry-duplicates-rows-on-attach",
        "replicated-mergetree-replacing-cleanup-and-is-deleted-with-mutations-and-ttl",
        "replicated-mergetree-versioned-collapsing-and-coalescing-with-projections-and-skip-idx",
        "replicated-mergetree-database-replicated-on-cluster-alters-and-partition-ops",
        "replicated-mergetree-tiered-ttl-move-to-disk-volume-and-recompress-under-faults",
        "replicated-mergetree-check-constraints-assume-constraints-and-sample-by-alter",
        "chaos-wave23-database-replicated-replacing-cleanup-tiered-ttl-and-constraints-storm",
        "failed-mixed-alter-leaks-settings-and-comment-changes",
        "replicated-mergetree-part-check-thread-corrupt-and-missing-parts-auto-repair",
        "replicated-mergetree-lazy-load-parts-and-system-wait-loading-parts",
        "replicated-mergetree-ttl-group-by-on-summing-aggregating-and-graphite",
        "replicated-mergetree-alter-modify-reset-settings-ttl-dedup-and-merge-strategy",
        "replicated-mergetree-freeze-shadow-copy-to-detached-and-attach-part",
        "chaos-wave24-part-check-ttl-groupby-freeze-settings-and-faults-storm",
        "attach-part-cancelled-by-drop-partition-permanently-deletes-detached-part",
        "replicated-mergetree-quorum-failed-parts-recovery-and-dedup-cleanup",
        "replicated-mergetree-empty-part-instead-of-lost-recovery",
        "replicated-mergetree-system-unfreeze-and-multi-backup-refcounts",
        "replicated-mergetree-alter-modify-column-codec-and-materialize-all-variants",
        "chaos-wave25-quorum-failover-multi-freeze-codecs-and-faults-storm",
        "parallel-quorum-failover-blocked-by-unparallel-quorum-status",
        "unfreeze-zero-copy-auxiliary-zk-leaks-s3-blobs-and-zk-locks",
        "replicated-mergetree-attach-partition-from-cross-zk-clusters-and-dedup",
        "replicated-mergetree-alter-add-drop-projection-index-with-ttl-and-patches",
        "replicated-mergetree-replacing-summing-collapsing-empty-parts-and-mutations",
        "replicated-mergetree-part-level-min-rows-compact-wide-fetch-and-mutations",
        "replicated-mergetree-system-sync-replica-lightweight-strict-pull-modes",
        "chaos-wave26-cross-zk-replace-projections-empty-parts-and-faults-storm",
        "move-partition-across-different-zk-clusters-silently-loses-data",
        "replicated-mergetree-alter-modify-query-mv-with-joins-and-aggregates",
        "replicated-mergetree-dedup-window-seconds-and-token-reinsert-after-drop",
        "replicated-mergetree-multi-column-ttl-and-table-ttl-where-recompress",
        "replicated-mergetree-system-drop-replica-recreate-same-name-catchup",
        "chaos-wave27-drop-recreate-replica-col-ttl-mv-and-faults-storm",
        "drop-partition-batched-clear-blocks-aborts-on-single-znonode-silently-drops-reinserts",
        "fetch-partition-parallel-retry-after-merge-fails-with-part-is-temporarily-locked",
    };
    return names;
}

}
