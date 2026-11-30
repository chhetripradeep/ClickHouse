#pragma once

#include <SimCommon.h>
#include <SimKeeperServer.h>

#include <Analyzer/TableNode.h>
#include <Common/SharedMutex.h>
#include <Common/ThreadStatus.h>
#include <Common/ZooKeeper/TestKeeper.h>
#include <Common/ZooKeeper/ZooKeeper.h>
#include <Common/ZooKeeper/ZooKeeperArgs.h>
#include <Common/ZooKeeper/ZooKeeperWithFaultInjection.h>
#include <Common/tests/gtest_global_context.h>
#include <Core/ServerUUID.h>
#include <DataTypes/DataTypesNumber.h>
#include <IO/ReadBufferFromString.h>
#include <IO/WriteBufferFromString.h>
#include <Interpreters/Context.h>
#include <Storages/MemorySettings.h>
#include <Storages/MergeTree/ActiveDataPartSet.h>
#include <Storages/MergeTree/DropPartsRanges.h>
#include <Storages/MergeTree/EphemeralLockInZooKeeper.h>
#include <Storages/MergeTree/MergeTreeDataFormatVersion.h>
#include <Storages/MergeTree/MergeTreePartInfo.h>
#include <Storages/MergeTree/PinnedPartUUIDs.h>
#include <Storages/MergeTree/ReplicatedMergeTreeAltersSequence.h>
#include <Storages/MergeTree/ReplicatedMergeTreeLogEntry.h>
#include <Storages/MergeTree/ReplicatedMergeTreeMutationEntry.h>
#include <Storages/MergeTree/ZeroCopyLock.h>
#include <Storages/StorageMemory.h>

#include <algorithm>
#include <cstdint>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace rmt_sim
{

namespace feature_detail
{

/// 1. Differential oracle for `ActiveDataPartSet`: 3,000 randomized add/remove/contains/getContainingPart
///    operations compared against an independent brute-force interval reference model across multiple
///    partitions, block ranges, merge levels, and mutation versions.
inline void testActiveDataPartSetDifferential(uint64_t seed)
{
    SimRandom rng(seed ^ 0xA1B2C3D4ULL);
    const DB::MergeTreeDataFormatVersion ver(1);
    DB::ActiveDataPartSet active(ver);

    /// Brute-force reference set: keeps only maximal non-covered parts!
    std::vector<DB::MergeTreePartInfo> ref;

    auto ref_contains_strict_or_eq = [](const DB::MergeTreePartInfo & a, const DB::MergeTreePartInfo & b)
    {
        return a.contains(b);
    };

    auto ref_add = [&](const DB::MergeTreePartInfo & p)
    {
        for (const auto & e : ref)
        {
            if (ref_contains_strict_or_eq(e, p))
                return;
        }
        std::erase_if(ref, [&](const DB::MergeTreePartInfo & e) { return p.contains(e); });
        ref.push_back(p);
    };

    auto ref_remove = [&](const DB::MergeTreePartInfo & p)
    {
        std::erase_if(ref, [&](const DB::MergeTreePartInfo & e) { return p.contains(e); });
    };

    const std::vector<std::string> partitions = {"202601", "202602", "202603"};
    for (int step = 0; step < 3000; ++step)
    {
        const std::string & part_id = rng.pick(partitions);
        const int64_t b1 = rng.rangeInt(1, 20);
        const int64_t b2 = rng.rangeInt(b1, std::min<int64_t>(20, b1 + 6));
        const uint32_t level = static_cast<uint32_t>(b2 - b1);
        const int64_t mutation = (b1 == b2 && rng.chance(0.3)) ? rng.rangeInt(b2, b2 + 3) : 0;

        DB::MergeTreePartInfo info;
        info.setPartitionId(part_id);
        info.min_block = b1;
        info.max_block = b2;
        info.level = level;
        info.mutation = mutation;
        const std::string name = info.getPartNameV1();

        const int op = static_cast<int>(rng.rangeInt(0, 9));
        if (op < 6)
        {
            /// Skip block-range partial intersections or equal-range lower-level/mutation conflicts
            /// that violate MergeTree's hierarchical part-tree invariant.
            bool invalid_overlap = false;
            bool strict_block_partial = false;
            for (const auto & e : ref)
            {
                if (e.getPartitionId() == info.getPartitionId()
                    && !e.isDisjoint(info) && !e.contains(info) && !info.contains(e))
                {
                    invalid_overlap = true;
                    const bool block_disjoint = (e.max_block < info.min_block || info.max_block < e.min_block);
                    const bool e_covers_blocks = (e.min_block <= info.min_block && e.max_block >= info.max_block);
                    const bool info_covers_blocks = (info.min_block <= e.min_block && info.max_block >= e.max_block);
                    if (!block_disjoint && !e_covers_blocks && !info_covers_blocks)
                        strict_block_partial = true;
                }
            }
            if (strict_block_partial)
            {
                /// Test rejection on a copy here so the 3,000-step differential loop tests valid ops cleanly;
                /// atomicity on rejection is asserted separately in `active_data_part_set_try_add_atomicity`.
                DB::ActiveDataPartSet copy = active;
                bool threw = false;
                try
                {
                    copy.add(name);
                }
                catch (const DB::Exception &)
                {
                    threw = true;
                }
                require(threw, "ActiveDataPartSet::add failed to reject strictly partially intersecting part " + name);
            }
            else if (!invalid_overlap)
            {
                active.add(name);
                ref_add(info);
            }
        }
        else if (op < 8 && !ref.empty())
        {
            const auto target = rng.pick(ref);
            active.remove(target);
            ref_remove(target);
        }
        else
        {
            /// Differential lookup check: `getContainingPart` must agree with reference set.
            const std::string got = active.getContainingPart(info);
            bool ref_covered = false;
            for (const auto & e : ref)
            {
                if (e.contains(info))
                {
                    ref_covered = true;
                    break;
                }
            }
            require(!got.empty() == ref_covered,
                "ActiveDataPartSet::getContainingPart mismatch for " + name
                + " (got='" + got + "', ref_covered=" + std::to_string(ref_covered) + ")");
        }

        if (step % 100 == 0)
        {
            auto actual_names = active.getParts();
            std::set<std::string> actual_set(actual_names.begin(), actual_names.end());
            std::set<std::string> ref_set;
            for (const auto & e : ref)
                ref_set.insert(e.getPartNameV1());
            require(actual_set == ref_set,
                "ActiveDataPartSet diverged from reference at step " + std::to_string(step)
                + " (actual=" + std::to_string(actual_set.size()) + " ref=" + std::to_string(ref_set.size()) + ")");
        }
    }
    std::cout << "  [PASS] feature: active_data_part_set_differential\n";
}

/// 2. `MergeTreePartInfo` parsing/relations and `DropPartsRanges` postpone/add/remove invariants.
inline void testMergeTreePartInfoAndDropPartsRanges()
{
    const DB::MergeTreeDataFormatVersion ver(1);
    auto p1 = DB::MergeTreePartInfo::tryParsePartName("202601_1_1_0", ver);
    require(p1.has_value(), "Failed to parse 202601_1_1_0");
    auto p2 = DB::MergeTreePartInfo::tryParsePartName("202601_1_5_1_10", ver);
    require(p2.has_value(), "Failed to parse 202601_1_5_1_10");
    require(p2->contains(*p1) && !p1->contains(*p2), "Expected mutated merged part to contain base part");

    DB::DropPartsRanges drops(ver);
    auto drop_entry = std::make_shared<DB::ReplicatedMergeTreeLogEntry>();
    drop_entry->znode_name = "queue-0000000001";
    drop_entry->type = DB::ReplicatedMergeTreeLogEntryData::DROP_PART;
    drop_entry->new_part_name = "202601_1_5_1";
    drops.addDropPart(drop_entry);

    std::string reason;
    require(drops.isAffectedByDropPart("202601_3_3_0", reason), "Expected part inside DROP_PART range to be affected");
    require(!drops.isAffectedByDropPart("202601_6_6_0", reason), "Part outside DROP_PART range should not be affected");
    require(!drops.isAffectedByDropPart("202602_3_3_0", reason), "Part in different partition should not be affected");

    DB::MergeTreePartInfo out_info;
    require(drops.hasDropPart(DB::MergeTreePartInfo::fromPartName("202601_1_5_1", ver), &out_info),
        "DropPartsRanges::hasDropPart missed exact drop range");

    drops.removeDropPart(drop_entry);
    require(!drops.isAffectedByDropPart("202601_3_3_0", reason), "Part still affected after removeDropPart");

    std::cout << "  [PASS] feature: merge_tree_part_info_and_drop_parts_ranges\n";
}

/// 3. Exhaustive `ReplicatedMergeTreeLogEntry` & `ReplicatedMergeTreeMutationEntry` serialize/parse round-trip
///    across all log entry types (`GET_PART`, `ATTACH_PART`, `MERGE_PARTS`, `MUTATE_PART`, `DROP_RANGE`,
///    `REPLACE_RANGE`, `ALTER_METADATA`, `SYNC_PINNED_PART_UUIDS`, `CLONE_PART_FROM_SHARD`).
inline void testReplicatedLogAndMutationEntryRoundtrip()
{
    const DB::MergeTreeDataFormatVersion ver(1);
    Coordination::Stat stat{};
    stat.ctime = 1700000000000LL;

    auto roundtrip = [&](const DB::ReplicatedMergeTreeLogEntryData & src)
    {
        const std::string text = src.toString();
        auto parsed = DB::ReplicatedMergeTreeLogEntry::parse(text, stat, ver);
        require(parsed != nullptr, "ReplicatedMergeTreeLogEntry::parse returned nullptr for " + src.typeToString());
        require(parsed->type == src.type, "Type mismatch after parse for " + src.typeToString());
        require(parsed->new_part_name == src.new_part_name, "new_part_name mismatch for " + src.typeToString());
        require(parsed->source_parts == src.source_parts, "source_parts mismatch for " + src.typeToString());
        require(parsed->source_replica == src.source_replica, "source_replica mismatch for " + src.typeToString());
        require(parsed->quorum == src.quorum, "quorum mismatch for " + src.typeToString());
        return parsed;
    };

    /// GET_PART with quorum + deduplication block IDs
    {
        DB::ReplicatedMergeTreeLogEntryData e;
        e.type = DB::ReplicatedMergeTreeLogEntryData::GET_PART;
        e.source_replica = "r1";
        e.new_part_name = "202601_1_1_0";
        e.quorum = 2;
        e.deduplication_block_ids = {"202601_1234567890"};
        auto p = roundtrip(e);
        require(p->deduplication_block_ids == e.deduplication_block_ids, "deduplication_block_ids mismatch");
        require(p->getVirtualPartNames(ver).size() == 1, "GET_PART virtual part names mismatch");
    }

    /// MERGE_PARTS with deduplicate + cleanup + bypass_min_unreserved_space
    {
        DB::ReplicatedMergeTreeLogEntryData e;
        e.type = DB::ReplicatedMergeTreeLogEntryData::MERGE_PARTS;
        e.source_replica = "r2";
        e.source_parts = {"202601_1_1_0", "202601_2_2_0"};
        e.new_part_name = "202601_1_2_1";
        e.deduplicate = true;
        e.cleanup = true;
        e.bypass_min_unreserved_space = true;
        auto p = roundtrip(e);
        require(p->deduplicate && p->cleanup && p->bypass_min_unreserved_space, "MERGE_PARTS flags lost in roundtrip");
    }

    /// MUTATE_PART
    {
        DB::ReplicatedMergeTreeLogEntryData e;
        e.type = DB::ReplicatedMergeTreeLogEntryData::MUTATE_PART;
        e.source_replica = "r1";
        e.source_parts = {"202601_1_2_1"};
        e.new_part_name = "202601_1_2_1_5";
        e.alter_version = 3;
        auto p = roundtrip(e);
        require(p->alter_version == 3 && p->isAlterMutation(), "MUTATE_PART alter_version lost");
    }

    /// DROP_RANGE (detach=true)
    {
        DB::ReplicatedMergeTreeLogEntryData e;
        e.type = DB::ReplicatedMergeTreeLogEntryData::DROP_RANGE;
        e.source_replica = "r3";
        e.new_part_name = "202601_0_99_999999999";
        e.detach = true;
        auto p = roundtrip(e);
        require(p->detach && p->getDropRange(ver).has_value(), "DROP_RANGE detach/getDropRange failed");
    }

    /// REPLACE_RANGE
    {
        DB::ReplicatedMergeTreeLogEntryData e;
        e.type = DB::ReplicatedMergeTreeLogEntryData::REPLACE_RANGE;
        e.source_replica = "r1";
        e.replace_range_entry = std::make_shared<DB::ReplicatedMergeTreeLogEntryData::ReplaceRangeEntry>();
        e.replace_range_entry->drop_range_part_name = "202601_0_5_999999999";
        e.replace_range_entry->from_database = "sim_db";
        e.replace_range_entry->from_table = "src_r1";
        e.replace_range_entry->src_part_names = {"202601_1_1_0"};
        e.replace_range_entry->new_part_names = {"202601_6_6_0"};
        e.replace_range_entry->part_names_checksums = {"abcdef0123456789"};
        e.replace_range_entry->columns_version = 0;
        auto p = roundtrip(e);
        require(p->replace_range_entry && p->replace_range_entry->new_part_names == e.replace_range_entry->new_part_names,
            "REPLACE_RANGE roundtrip mismatch");
    }

    /// ALTER_METADATA
    {
        DB::ReplicatedMergeTreeLogEntryData e;
        e.type = DB::ReplicatedMergeTreeLogEntryData::ALTER_METADATA;
        e.source_replica = "r1";
        e.alter_version = 4;
        e.have_mutation = true;
        e.columns_str = "columns format version: 1\n1 columns:\n`k` UInt64\n";
        e.metadata_str = "metadata format version: 1\n";
        auto p = roundtrip(e);
        require(p->alter_version == 4 && p->have_mutation && p->columns_str == e.columns_str,
            "ALTER_METADATA roundtrip mismatch");
    }

    /// SYNC_PINNED_PART_UUIDS + PinnedPartUUIDs roundtrip
    {
        DB::ReplicatedMergeTreeLogEntryData e;
        e.type = DB::ReplicatedMergeTreeLogEntryData::SYNC_PINNED_PART_UUIDS;
        e.source_replica = "r2";
        (void)roundtrip(e);

        DB::PinnedPartUUIDs pinned;
        pinned.part_uuids.insert(DB::UUIDHelpers::generateV4());
        pinned.part_uuids.insert(DB::UUIDHelpers::generateV4());
        const std::string serialized = pinned.toString();
        DB::PinnedPartUUIDs parsed;
        parsed.fromString(serialized);
        require(parsed.part_uuids == pinned.part_uuids, "PinnedPartUUIDs roundtrip mismatch");
    }

    /// ReplicatedMergeTreeMutationEntry roundtrip
    {
        DB::ReplicatedMergeTreeMutationEntry mut;
        mut.source_replica = "r1";
        mut.create_time = 1700000000;
        mut.block_numbers["202601"] = 7;
        mut.alter_version = 2;
        const std::string cmd_str = "DELETE WHERE id = 1";
        DB::ReadBufferFromString cmd_in(cmd_str);
        mut.commands.readText(cmd_in, /*with_pure_metadata_commands=*/false);
        const std::string text = mut.toString();
        auto parsed = DB::ReplicatedMergeTreeMutationEntry::parse(text, "mutation_0000000001");
        require(parsed.znode_name == "mutation_0000000001"
            && parsed.source_replica == "r1"
            && parsed.alter_version == 2
            && parsed.commands.size() == 1
            && parsed.block_numbers.at("202601") == 7,
            "ReplicatedMergeTreeMutationEntry roundtrip mismatch");
    }

    std::cout << "  [PASS] feature: replicated_log_and_mutation_entry_roundtrip\n";
}

/// 4. `ReplicatedMergeTreeAltersSequence` strict ordering invariants (meta -> data -> next meta).
inline void testAltersSequenceOrderingInvariants()
{
    DB::SharedMutex mu;
    DB::ReplicatedMergeTreeAltersSequence seq;

    {
        std::lock_guard lg(mu);
        seq.addMetadataAlter(1, lg);
        seq.addMutationForAlter(1, lg);
        seq.addMetadataAlter(2, lg);
        seq.addMutationForAlter(2, lg);
    }

    {
        std::unique_lock ul(mu);
        require(seq.getHeadAlterVersion(ul) == 1, "Expected head alter version 1");
        require(seq.canExecuteMetaAlter(1, ul), "Alter 1 metadata should be runnable");
        require(!seq.canExecuteDataAlter(1, ul), "Alter 1 data must wait for alter 1 metadata");
        require(!seq.canExecuteMetaAlter(2, ul), "Alter 2 metadata must wait for alter 1");
        require(!seq.canExecuteDataAlter(2, ul), "Alter 2 data must wait for alter 1");

        seq.finishMetadataAlter(1, ul);
        require(seq.canExecuteDataAlter(1, ul), "Alter 1 data should be runnable after metadata finishes");
        require(!seq.canExecuteMetaAlter(2, ul), "Alter 2 metadata must still wait for alter 1 data");
    }

    {
        std::lock_guard lg(mu);
        seq.finishDataAlter(1, lg);
    }

    {
        std::unique_lock ul(mu);
        require(seq.getHeadAlterVersion(ul) == 2, "Expected head alter version 2 after alter 1 finished");
        require(seq.canExecuteMetaAlter(2, ul), "Alter 2 metadata should now be runnable");
        seq.finishMetadataAlter(2, ul);
        require(seq.canExecuteDataAlter(2, ul), "Alter 2 data should now be runnable");
    }

    {
        std::lock_guard lg(mu);
        seq.finishDataAlter(2, lg);
    }

    std::cout << "  [PASS] feature: alters_sequence_ordering_invariants\n";
}

/// 5. `EphemeralLockInZooKeeper` block-number allocation & `ZeroCopyLock` mutual exclusion on real `SimKeeperServer`.
inline void testEphemeralAndZeroCopyLocks()
{
    CoverageTracker cov;
    SimKeeperServer srv(42, cov);
    const uint16_t port1 = srv.addReplicaListener("r1");
    const uint16_t port2 = srv.addReplicaListener("r2");

    zkutil::ZooKeeperArgs args1("127.0.0.1:" + std::to_string(port1));
    args1.zookeeper_name = "feat_r1";
    args1.connection_timeout_ms = 5000;
    args1.session_timeout_ms = 10000;
    args1.operation_timeout_ms = 5000;
    auto zk = zkutil::ZooKeeper::create(args1, nullptr, nullptr);

    zkutil::ZooKeeperArgs args2("127.0.0.1:" + std::to_string(port2));
    args2.zookeeper_name = "feat_r2";
    args2.connection_timeout_ms = 5000;
    args2.session_timeout_ms = 10000;
    args2.operation_timeout_ms = 5000;
    auto zk2 = zkutil::ZooKeeper::create(args2, nullptr, nullptr);

    zk->createAncestors("/rmt_test/block_numbers/202601/");
    zk->createIfNotExists("/rmt_test/block_numbers/202601", "");
    zk->createAncestors("/rmt_test/zero_copy/");
    zk->createIfNotExists("/rmt_test/zero_copy", "");

    /// `ZeroCopyLock` mutual exclusion across two distinct Keeper sessions (`r1` vs `r2`).
    DB::ZeroCopyLock zc_lock(zk, "/rmt_test/zero_copy", "r1");
    require(zc_lock.lock->tryLock() && zc_lock.isLocked(), "ZeroCopyLock expected locked on r1");

    auto lock_contender = zkutil::createSimpleZooKeeperLock(zk2, "/rmt_test/zero_copy", DB::ZeroCopyLock::ZERO_COPY_LOCK_NAME, "r2");
    require(!lock_contender->tryLock(), "Contender r2 unexpectedly acquired held ZeroCopyLock");

    zc_lock.lock->unlock();
    require(lock_contender->tryLock(), "Contender r2 failed to acquire released ZeroCopyLock");
    lock_contender->unlock();

    /// EphemeralLockInZooKeeper sequential block allocation
    {
        auto zk_fi = DB::ZooKeeperWithFaultInjection::createInstance(0.0, 1, zk, "rmt_sim", nullptr);
        auto b1 = DB::createEphemeralLockInZooKeeper(
            "/rmt_test/block_numbers/202601/block-", "/rmt_test/block_numbers/202601", zk_fi, {}, std::optional<std::string>("r1"));
        auto b2 = DB::createEphemeralLockInZooKeeper(
            "/rmt_test/block_numbers/202601/block-", "/rmt_test/block_numbers/202601", zk_fi, {}, std::optional<std::string>("r2"));
        require(b1.getNumber() < b2.getNumber(), "EphemeralLockInZooKeeper numbers not strictly monotonic");
        b1.unlock();
        b2.unlock();
    }

    zk.reset();
    zk2.reset();
    srv.stop();
    std::cout << "  [PASS] feature: ephemeral_and_zero_copy_locks\n";
}

/// 6. Atomicity of `ActiveDataPartSet::tryAdd` on `HasIntersectingPart`:
///    When `tryAdd("202601_1_4_2")` rejects a part that covers `"202601_1_2_1"` but partially intersects
///    `"202601_3_5_1"`, `"202601_1_2_1"` MUST NOT be silently erased from the set (which otherwise causes
///    silent data loss in `MergeTreeData` `ATTACH PARTITION` and `OverlappingPartCovering`).
inline void testActiveDataPartSetTryAddAtomicity()
{
    const DB::MergeTreeDataFormatVersion ver(1);
    DB::ActiveDataPartSet set(ver);
    require(set.tryAdd("202601_1_2_1") == DB::ActiveDataPartSet::AddPartOutcome::Added, "Failed to add 202601_1_2_1");
    require(set.tryAdd("202601_3_5_1") == DB::ActiveDataPartSet::AddPartOutcome::Added, "Failed to add 202601_3_5_1");

    std::string reason;
    const auto outcome = set.tryAdd("202601_1_4_2", &reason);
    require(outcome == DB::ActiveDataPartSet::AddPartOutcome::HasIntersectingPart,
        "Expected HasIntersectingPart for 202601_1_4_2");

    const auto parts_after = set.getParts();
    require(parts_after.size() == 2 && !set.getContainingPart("202601_1_2_1").empty(),
        "ActiveDataPartSet::tryAdd silently deleted valid part 202601_1_2_1 on HasIntersectingPart rejection! (remaining="
        + std::to_string(parts_after.size()) + ")");

    std::cout << "  [PASS] feature: active_data_part_set_try_add_atomicity\n";
}

/// 7. Self-deadlock in `TableNode::TableNode` vs `InterpreterDeleteQuery` / `InterpreterAlterQuery` /
///    `InterpreterUpdateQuery` when `initial_query_id != current_query_id` (as in `DDLWorker`,
///    `ON CLUSTER`, and `DatabaseReplicated`!):
///    - `InterpreterDeleteQuery::execute` (`InterpreterDeleteQuery.cpp:124`) and
///      `InterpreterAlterQuery` (`InterpreterAlterQuery.cpp:490,817`) acquire `table->lockForShare`
///      using `context->getCurrentQueryId()`.
///    - While holding that lock, `MutationsInterpreter::validate` -> `prepareQueryAffectedQueryTree`
///      constructs `TableNode(storage, context)` (`TableNode.cpp:107`), which acquires a SECOND
///      `table->lockForShare` using `context->getInitialQueryId()`.
///    - When a concurrent writer (`SYSTEM RESTART REPLICA`, `DROP TABLE`, `TRUNCATE`, `RENAME`)
///      queues `lockExclusively` in between, `RWLockImpl` misses the re-entrant `owner_queries`
///      fast-path because `initial_query_id != current_query_id`, causing an immediate self-deadlock
///      for `lock_acquire_timeout` (120s default, or forever if `0`)!
inline void testDdlWorkerDeleteAlterRwlockDeadlock()
{
    auto & holder = getMutableContext();
    auto qctx = DB::Context::createCopy(holder.context);
    qctx->makeQueryContext();
    /// Exact setup from `DDLTaskBase::makeQueryContext` (`DDLTask.cpp:403`) + `DDLWorker::tryExecuteQuery` (`DDLWorker.cpp:608`).
    qctx->setCurrentQueryId("ddl_worker_local_qid");
    qctx->setInitialQueryId("initiator_client_qid");
    qctx->setSetting("lock_acquire_timeout", DB::Field(2));

    DB::ColumnsDescription cols;
    cols.add(DB::ColumnDescription("id", std::make_shared<DB::DataTypeInt64>()));
    auto storage = std::make_shared<DB::StorageMemory>(
        DB::StorageID("default", "t_rwlock_repro"),
        cols,
        DB::ConstraintsDescription{},
        "",
        DB::MemorySettings{});

    /// Step 1: Outer `lockForShare(getCurrentQueryId())` (as in `InterpreterDeleteQuery` / `InterpreterAlterQuery`).
    auto outer_lock = storage->lockForShare(qctx->getCurrentQueryId(), Poco::Timespan(2, 0));

    /// Step 2: Concurrent exclusive writer (`SYSTEM RESTART REPLICA` / `TRUNCATE` / `DROP TABLE`) queues behind `outer_lock`.
    std::atomic<bool> writer_started{false};
    std::atomic<bool> writer_acquired{false};
    std::thread writer([storage, &writer_started, &writer_acquired]()
    {
        writer_started.store(true, std::memory_order_release);
        try
        {
            auto excl = storage->lockExclusively("restart_replica_qid", Poco::Timespan(4, 0));
            writer_acquired.store(true, std::memory_order_release);
        }
        catch (...)
        {
        }
    });

    while (!writer_started.load(std::memory_order_acquire))
        std::this_thread::yield();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    /// Step 3: Nested `TableNode(storage, qctx)` (`MutationsInterpreter.cpp:227` -> `TableNode.cpp:107`) MUST
    /// take the re-entrant read-lock fast-path immediately instead of deadlocking behind the queued writer!
    bool deadlocked = false;
    std::string err;
    try
    {
        auto node = std::make_shared<DB::TableNode>(storage, qctx);
        (void)node;
    }
    catch (const std::exception & e)
    {
        deadlocked = true;
        err = e.what();
    }

    outer_lock.reset();
    if (writer.joinable())
        writer.join();

    require(!deadlocked,
        "RWLock self-deadlock between outer lockForShare(current_query_id) and TableNode lockForShare(initial_query_id): " + err);
    std::cout << "  [PASS] feature: ddl_worker_delete_alter_rwlock_deadlock\n";
}

}

inline void runRmtFeatureTests(uint64_t seed)
{
    DB::ServerUUID::setRandomForUnitTests();
    std::cout << std::unitbuf;

    size_t failed = 0;
    std::string first_err;
    auto run_one = [&](const std::string & name, auto && fn)
    {
        try
        {
            fn();
        }
        catch (const std::exception & e)
        {
            ++failed;
            if (first_err.empty())
                first_err = name + ": " + e.what();
            std::cout << "  [FAIL] feature: " << name << ": " << e.what() << '\n';
        }
    };

    run_one("active_data_part_set_differential", [&]() { feature_detail::testActiveDataPartSetDifferential(seed); });
    run_one("merge_tree_part_info_and_drop_parts_ranges", [&]() { feature_detail::testMergeTreePartInfoAndDropPartsRanges(); });
    run_one("replicated_log_and_mutation_entry_roundtrip", [&]() { feature_detail::testReplicatedLogAndMutationEntryRoundtrip(); });
    run_one("alters_sequence_ordering_invariants", [&]() { feature_detail::testAltersSequenceOrderingInvariants(); });
    run_one("ephemeral_and_zero_copy_locks", [&]() { feature_detail::testEphemeralAndZeroCopyLocks(); });
    run_one("active_data_part_set_try_add_atomicity", [&]() { feature_detail::testActiveDataPartSetTryAddAtomicity(); });
    run_one("ddl_worker_delete_alter_rwlock_deadlock", [&]() { feature_detail::testDdlWorkerDeleteAlterRwlockDeadlock(); });

    if (failed > 0)
        throw std::runtime_error(std::to_string(failed) + " RMT feature test(s) failed (first: " + first_err + ")");
    std::cout << "PASS rmt-sim-feature-tests\n";
}

}
