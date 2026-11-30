#pragma once

#include <SimCommon.h>
#include <SimInterserverServer.h>
#include <SimKeeperServer.h>
#include <SimRmtOracle.h>
#include <SimZeroCopyStorage.h>

#include <AggregateFunctions/registerAggregateFunctions.h>
#include <Common/Config/ConfigProcessor.h>
#include <Common/QueryScope.h>
#include <Common/ThreadStatus.h>
#include <Common/ZooKeeper/ZooKeeperCommon.h>
#include <Common/tests/gtest_global_context.h>
#include <Core/BackgroundSchedulePool.h>
#include <Core/ServerUUID.h>
#include <Core/Settings.h>
#include <Databases/DatabaseAtomic.h>
#include <Databases/DatabaseMemory.h>
#include <Databases/registerDatabases.h>
#include <Disks/DiskObjectStorage/ObjectStorages/ObjectStorageFactory.h>
#include <Disks/registerDisks.h>
#include <Formats/registerFormats.h>
#include <Functions/registerFunctions.h>
#include <IO/ReadBufferFromString.h>
#include <IO/SharedThreadPools.h>
#include <IO/WriteBufferFromString.h>
#include <Interpreters/AsynchronousInsertQueue.h>
#include <Interpreters/Context.h>
#include <Interpreters/DatabaseCatalog.h>
#include <Interpreters/SecretArgumentsRegistry.h>
#include <Interpreters/executeQuery.h>
#include <Interpreters/registerInterpreters.h>
#include <Parsers/SecretArguments.h>
#include <Parsers/registerParsers.h>
#include <Storages/MergeTree/MergeTreeData.h>
#include <Storages/StorageReplicatedMergeTree.h>
#include <Storages/System/attachSystemTables.h>
#include <Storages/registerStorages.h>

#include <Poco/ConsoleChannel.h>
#include <Poco/FormattingChannel.h>
#include <Poco/Logger.h>
#include <Poco/PatternFormatter.h>
#include <Poco/Util/XMLConfiguration.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

namespace rmt_sim
{

namespace sim_init_detail
{
inline std::shared_ptr<SimZeroCopyObjectStorage::OracleState> & globalZeroCopyOracle()
{
    static std::shared_ptr<SimZeroCopyObjectStorage::OracleState> instance;
    return instance;
}

inline CoverageTracker *& globalCoveragePtr()
{
    static CoverageTracker * ptr = nullptr;
    return ptr;
}
}

/// Real multi-replica `StorageReplicatedMergeTree` simulation cluster running inside one isolated process:
/// - 1 shared fault-injecting `SimKeeperServer` (backed by real `DB::KeeperStorage`) with N dedicated
///   loopback ports (`auxiliary_zookeepers.sim_r1..sim_rN`) so every RPC is attributed per replica.
/// - 1 fault-injecting `SimInterserverServer` (wrapping real `DB::InterserverIOHTTPHandler`) for `DataPartsExchange`.
/// - Local disk + optional `DiskObjectStorage` backed by `SimZeroCopyObjectStorage` (`allow_remote_fs_zero_copy_replication`).
/// - Real `DatabaseAtomic` (`sim_db`) executing real ClickHouse SQL via `DB::executeQuery`.
class SimRmtCluster
{
public:
    SimRmtCluster(
        const std::filesystem::path & root_dir_,
        const RmtBuggifyConfig & cfg_,
        CoverageTracker & coverage_)
        : root_dir(root_dir_)
        , cfg(cfg_)
        , coverage(coverage_)
        , rng(cfg_.seed)
        , keeper(cfg_.seed, coverage_)
        , aux_keeper(cfg_.seed ^ 0xA0B1C2D3E4F50617ULL, coverage_)
    {
        if (std::filesystem::exists(root_dir))
            std::filesystem::remove_all(root_dir);
        std::filesystem::create_directories(root_dir / "data");
        std::filesystem::create_directories(root_dir / "metadata");
        std::filesystem::create_directories(root_dir / "tmp");
        std::filesystem::create_directories(root_dir / "user_files");
        std::filesystem::create_directories(root_dir / "s3_blobs");
        std::filesystem::create_directories(root_dir / "s3_meta");
        std::filesystem::create_directories(root_dir / "disk_hot");
        std::filesystem::create_directories(root_dir / "disk_cold");
        std::filesystem::create_directories(root_dir / "disk_jbod_1");
        std::filesystem::create_directories(root_dir / "disk_jbod_2");
        std::filesystem::create_directories(root_dir / "disk_enc_base");
        std::filesystem::create_directories(root_dir / "backups");

        DB::ServerUUID::setRandomForUnitTests();
        DB::MainThreadStatus::getInstance();

        static std::once_flag reg_once;
        std::call_once(reg_once, []()
        {
            DB::setSecretArgumentsFinder(&DB::SecretArgumentsRegistry::instance());
            DB::registerInterpreters();
            DB::registerParsers();
            DB::registerFunctions();
            DB::registerAggregateFunctions();
            DB::registerFormats();
            DB::registerDatabases();
            DB::registerStorages();
            DB::registerDisks(/*global_skip_access_check=*/true);
            DB::ObjectStorageFactory::instance().registerObjectStorageType(
                "sim_zero_copy_s3",
                [](const std::string & name,
                   const Poco::Util::AbstractConfiguration & config,
                   const std::string & config_prefix,
                   const DB::ContextPtr &,
                   bool,
                   bool,
                   DB::RemoteHostFilterCheck) -> DB::ObjectStoragePtr
                {
                    const std::string key_prefix = config.getString(config_prefix + ".path");
                    auto oracle = sim_init_detail::globalZeroCopyOracle();
                    auto * cov = sim_init_detail::globalCoveragePtr();
                    require(oracle && cov, "sim_zero_copy_s3 oracle/coverage not initialized");
                    return std::make_shared<SimZeroCopyObjectStorage>(name, key_prefix, oracle, *cov);
                });
        });

        zero_copy_oracle = std::make_shared<SimZeroCopyObjectStorage::OracleState>();
        zero_copy_oracle->rng = SimRandom(cfg.seed ^ 0x55AA55AA12345678ULL);
        zero_copy_oracle->transient_error_prob = cfg.s3_transient_error_prob;
        sim_init_detail::globalZeroCopyOracle() = zero_copy_oracle;
        sim_init_detail::globalCoveragePtr() = &coverage;

        /// Initialize all ClickHouse static thread pools (parts loading, cleaning, prefixes deserialization, IO, etc.).
#define RMT_SIM_INIT_POOL(SUFFIX, NAME, METRIC) DB::get##SUFFIX##ThreadPool().initializeWithDefaultSettingsIfNotInitialized();
        APPLY_FOR_STATIC_THREAD_POOLS(RMT_SIM_INIT_POOL)
#undef RMT_SIM_INIT_POOL

        /// Start dedicated Keeper loopback ports for each replica plus an admin port.
        for (int i = 1; i <= cfg.num_replicas; ++i)
        {
            const std::string rname = replicaName(i);
            replica_names.push_back(rname);
            keeper.addReplicaListener(rname);
        }
        keeper.addReplicaListener("admin");
        aux_keeper.addReplicaListener("aux_iso");

        auto & holder = getMutableContext();
        global_context = holder.context;
        global_context->setPath((root_dir / "data").string() + "/");
        global_context->setTemporaryStoragePath((root_dir / "tmp").string() + "/", 1024ULL * 1024ULL * 1024ULL);
        global_context->setUserFilesPath((root_dir / "user_files").string() + "/");
        global_context->setMarkCache("SLRU", 16ULL * 1024ULL * 1024ULL, 0.5);
        global_context->setUncompressedCache("SLRU", 16ULL * 1024ULL * 1024ULL, 0.5);
        global_context->setQueryConditionCache("SLRU", 8ULL * 1024ULL * 1024ULL, 0.5);

        /// Build server XML configuration with auxiliary_zookeepers (one per replica!) and storage_configuration.
        std::ostringstream xml;
        xml << "<clickhouse>\n"
            << "  <default_profile>default</default_profile>\n"
            << "  <database_atomic_delay_before_drop_table_sec>0</database_atomic_delay_before_drop_table_sec>\n"
            << "  <path>" << (root_dir / "data").string() << "/</path>\n"
            << "  <zookeeper>\n"
            << "    <node><host>127.0.0.1</host><port>" << keeper.getPort("admin") << "</port></node>\n"
            << "    <session_timeout_ms>5000</session_timeout_ms>\n"
            << "    <operation_timeout_ms>3000</operation_timeout_ms>\n"
            << "  </zookeeper>\n"
            << "  <auxiliary_zookeepers>\n";
        for (const auto & rname : replica_names)
        {
            xml << "    <sim_" << rname << ">\n"
                << "      <node><host>127.0.0.1</host><port>" << keeper.getPort(rname) << "</port></node>\n"
                << "      <session_timeout_ms>5000</session_timeout_ms>\n"
                << "      <operation_timeout_ms>3000</operation_timeout_ms>\n"
                << "    </sim_" << rname << ">\n";
        }
        xml << "    <sim_aux_isolated>\n"
            << "      <node><host>127.0.0.1</host><port>" << aux_keeper.getPort("aux_iso") << "</port></node>\n"
            << "      <session_timeout_ms>5000</session_timeout_ms>\n"
            << "      <operation_timeout_ms>3000</operation_timeout_ms>\n"
            << "    </sim_aux_isolated>\n"
            << "  </auxiliary_zookeepers>\n"
            << "  <graphite_rollup>\n"
            << "    <path_column_name>Path</path_column_name>\n"
            << "    <time_column_name>Time</time_column_name>\n"
            << "    <value_column_name>Value</value_column_name>\n"
            << "    <version_column_name>Version</version_column_name>\n"
            << "    <default>\n"
            << "      <function>avg</function>\n"
            << "      <retention><age>0</age><precision>60</precision></retention>\n"
            << "    </default>\n"
            << "  </graphite_rollup>\n"
            << "  <storage_configuration>\n"
            << "    <disks>\n"
            << "      <sim_s3>\n"
            << "        <type>object_storage</type>\n"
            << "        <object_storage_type>sim_zero_copy_s3</object_storage_type>\n"
            << "        <path>" << (root_dir / "s3_blobs").string() << "/</path>\n"
            << "        <metadata_path>" << (root_dir / "s3_meta").string() << "/</metadata_path>\n"
            << "        <metadata_type>local</metadata_type>\n"
            << "      </sim_s3>\n"
            << "      <sim_hot>\n"
            << "        <type>local</type>\n"
            << "        <path>" << (root_dir / "disk_hot").string() << "/</path>\n"
            << "      </sim_hot>\n"
            << "      <sim_cold>\n"
            << "        <type>local</type>\n"
            << "        <path>" << (root_dir / "disk_cold").string() << "/</path>\n"
            << "      </sim_cold>\n"
            << "      <sim_jbod_1>\n"
            << "        <type>local</type>\n"
            << "        <path>" << (root_dir / "disk_jbod_1").string() << "/</path>\n"
            << "      </sim_jbod_1>\n"
            << "      <sim_jbod_2>\n"
            << "        <type>local</type>\n"
            << "        <path>" << (root_dir / "disk_jbod_2").string() << "/</path>\n"
            << "      </sim_jbod_2>\n"
            << "      <sim_enc_base>\n"
            << "        <type>local</type>\n"
            << "        <path>" << (root_dir / "disk_enc_base").string() << "/</path>\n"
            << "      </sim_enc_base>\n"
            << "      <sim_encrypted>\n"
            << "        <type>encrypted</type>\n"
            << "        <disk>sim_enc_base</disk>\n"
            << "        <key>0123456789abcdef</key>\n"
            << "        <path>enc/</path>\n"
            << "      </sim_encrypted>\n"
            << "      <sim_backup>\n"
            << "        <type>local</type>\n"
            << "        <path>" << (root_dir / "backups").string() << "/</path>\n"
            << "      </sim_backup>\n"
            << "    </disks>\n"
            << "    <policies>\n"
            << "      <sim_s3_policy>\n"
            << "        <volumes>\n"
            << "          <main><disk>sim_s3</disk></main>\n"
            << "        </volumes>\n"
            << "      </sim_s3_policy>\n"
            << "      <sim_tiered_policy>\n"
            << "        <volumes>\n"
            << "          <hot><disk>sim_hot</disk></hot>\n"
            << "          <cold><disk>sim_cold</disk></cold>\n"
            << "        </volumes>\n"
            << "      </sim_tiered_policy>\n"
            << "      <sim_jbod_policy>\n"
            << "        <volumes>\n"
            << "          <jbod_vol>\n"
            << "            <disk>sim_jbod_1</disk>\n"
            << "            <disk>sim_jbod_2</disk>\n"
            << "            <load_balancing>round_robin</load_balancing>\n"
            << "          </jbod_vol>\n"
            << "        </volumes>\n"
            << "      </sim_jbod_policy>\n"
            << "      <sim_encrypted_policy>\n"
            << "        <volumes>\n"
            << "          <enc_vol><disk>sim_encrypted</disk></enc_vol>\n"
            << "        </volumes>\n"
            << "      </sim_encrypted_policy>\n"
            << "    </policies>\n"
            << "  </storage_configuration>\n"
            << "  <backups>\n"
            << "    <allowed_disk>sim_backup</allowed_disk>\n"
            << "  </backups>\n"
            << "</clickhouse>\n";

        std::istringstream iss(xml.str());
        config_ptr = new Poco::Util::XMLConfiguration(iss);
        global_context->setConfig(config_ptr);
        {
            const std::string users_xml = R"(<clickhouse>
  <profiles><default/></profiles>
  <quotas><default/></quotas>
  <users>
    <default>
      <password></password>
      <networks><ip>::/0</ip></networks>
      <profile>default</profile>
      <quota>default</quota>
      <access_management>1</access_management>
    </default>
  </users>
</clickhouse>)";
            std::istringstream uiss(users_xml);
            Poco::AutoPtr<Poco::Util::XMLConfiguration> users_cfg(new Poco::Util::XMLConfiguration(uiss));
            global_context->setUsersConfig(users_cfg);
            global_context->setDefaultProfiles(*config_ptr);
            global_context->setCurrentProfile("default");
        }
        global_context->updateInterserverCredentials(*config_ptr);
        global_context->reloadAuxiliaryZooKeepersConfigIfChanged(config_ptr);

        /// Start fault-injecting interserver HTTP server for `DataPartsExchange`.
        interserver = std::make_unique<SimInterserverServer>(global_context, cfg.seed, coverage);
        global_context->setInterserverIOAddress("127.0.0.1", interserver->getPort());
        global_context->setInterserverScheme("http");

        /// Attach `system` database (`system.one`) and clean `sim_db` database.
        auto & catalog = DB::DatabaseCatalog::instance();
        catalog.createBackgroundTasks();
        catalog.initializeAndLoadTemporaryDatabase();
        catalog.startReplicatedDDLQueries();
        if (!catalog.tryGetDatabase(DB::DatabaseCatalog::SYSTEM_DATABASE))
        {
            auto system_db = std::make_shared<DB::DatabaseMemory>(DB::DatabaseCatalog::SYSTEM_DATABASE, global_context);
            catalog.attachDatabase(DB::DatabaseCatalog::SYSTEM_DATABASE, system_db);
            DB::attachSystemTablesServer(global_context, *system_db, /*has_zookeeper=*/true, /*has_keeper_server=*/false);
        }
        const auto db_meta_path = (root_dir / "metadata" / "sim_db").string() + "/";
        std::filesystem::create_directories(db_meta_path);
        auto db = std::make_shared<DB::DatabaseAtomic>("sim_db", db_meta_path, DB::UUIDHelpers::generateV4(), global_context);
        catalog.attachDatabase("sim_db", db);
        catalog.startupBackgroundTasks();
        global_context->setAsynchronousInsertQueue(std::make_shared<DB::AsynchronousInsertQueue>(global_context, 4, false));
        global_context->setCurrentDatabase("sim_db");
    }

    ~SimRmtCluster()
    {
        shutdown();
    }

    void shutdown()
    {
        if (is_shutdown.exchange(true))
            return;
        keeper.clearFaults();
        aux_keeper.clearFaults();
        if (interserver)
            interserver->clearFaults();

        /// Drop/detach all tables cleanly before stopping interserver & keeper.
        try
        {
            auto & catalog = DB::DatabaseCatalog::instance();
            if (auto db = catalog.tryGetDatabase("sim_db"))
            {
                std::vector<std::string> names;
                for (auto it = db->getTablesIterator(global_context); it->isValid(); it->next())
                    names.push_back(it->name());
                for (const auto & t : names)
                {
                    try
                    {
                        execSQL("DETACH TABLE IF EXISTS sim_db." + t + " SYNC");
                    }
                    catch (...)
                    {
                    }
                }
            }
        }
        catch (...)
        {
        }

        /// Shut down ClickHouse background executors & catalog cleanly before `atexit` static teardown.
        try
        {
            global_context->shutdown();
        }
        catch (...)
        {
        }

        if (interserver)
            interserver->stop();
        aux_keeper.stop();
        keeper.stop();
        std::error_code ec;
        std::filesystem::remove_all(root_dir, ec);
    }

    static std::string replicaName(int idx_1based)
    {
        return "r" + std::to_string(idx_1based);
    }

    static std::string tableName(const std::string & prefix, int idx_1based)
    {
        return prefix + "_" + replicaName(idx_1based);
    }

    std::string execSQL(const std::string & query, const std::map<std::string, std::string> & extra_settings = {})
    {
        auto qctx = DB::Context::createCopy(global_context);
        qctx->makeQueryContext();
        qctx->getClientInfo().query_kind = DB::ClientInfo::QueryKind::INITIAL_QUERY;
        qctx->setCurrentQueryId("sim_q_" + std::to_string(query_seq.fetch_add(1, std::memory_order_relaxed) + 1));
        qctx->setCurrentDatabase("sim_db");
        qctx->setSetting("allow_deprecated_database_ordinary", true);
        qctx->setSetting("async_insert", false);
        for (const auto & [k, v] : extra_settings)
            qctx->setSetting(k, v);

        auto query_scope = DB::QueryScope::create(qctx);
        DB::ReadBufferFromString in(query);
        std::string out_str;
        DB::WriteBufferFromString out(out_str);
        DB::executeQuery(in, out, qctx, {});
        out.finalize();
        return out_str;
    }

    void createReplicatedTable(
        const std::string & prefix,
        const std::string & columns_sql = "part_key Int64, id Int64, val Int64, tag String",
        const std::string & engine_name = "ReplicatedMergeTree",
        const std::string & engine_extra_args = "",
        const std::string & extra_settings_sql = "")
    {
        const std::string zk_path = "/clickhouse/tables/" + prefix;
        for (int i = 1; i <= cfg.num_replicas; ++i)
        {
            const std::string rname = replicaName(i);
            const std::string tname = tableName(prefix, i);
            std::ostringstream sql;
            sql << "CREATE TABLE sim_db." << tname << " (" << columns_sql << ") "
                << "ENGINE = " << engine_name << "('sim_" << rname << ":" << zk_path << "', '" << rname << "'";
            if (!engine_extra_args.empty())
                sql << ", " << engine_extra_args;
            sql << ") PARTITION BY part_key ORDER BY (part_key, id) SETTINGS "
                << "min_bytes_for_wide_part = " << cfg.min_bytes_for_wide_part
                << ", cleanup_delay_period = " << cfg.cleanup_delay_period
                << ", cleanup_delay_period_random_add = 0"
                << ", old_parts_lifetime = " << cfg.old_parts_lifetime
                << ", merge_selecting_sleep_ms = 50"
                << ", max_merge_selecting_sleep_ms = 200"
                << ", max_postpone_time_for_failed_mutations_ms = 500"
                << ", max_postpone_time_for_failed_replicated_fetches_ms = 500"
                << ", replicated_fetches_http_connection_timeout = 2"
                << ", replicated_fetches_http_send_timeout = 3"
                << ", replicated_fetches_http_receive_timeout = 3";
            if (cfg.zero_copy_s3)
            {
                sql << ", storage_policy = 'sim_s3_policy'"
                    << ", allow_remote_fs_zero_copy_replication = 1";
            }
            if (!extra_settings_sql.empty())
                sql << ", " << extra_settings_sql;
            execSQL(sql.str());
        }
        coverage.hit("rmt_tables_created");
    }

    /// Flexible helper for creating any `Replicated*MergeTree` variant with custom schema,
    /// partition/order/TTL clauses, and optional per-replica settings callback (e.g. mixed Compact/Wide).
    void createCustomReplicatedTable(
        const std::string & prefix,
        const std::string & columns_and_indexes_sql,
        const std::string & engine_name,
        const std::string & engine_extra_args,
        const std::string & partition_by_sql,
        const std::string & order_by_sql,
        const std::string & ttl_sql = "",
        std::function<std::string(int)> per_replica_settings_fn = {})
    {
        const std::string zk_path = "/clickhouse/tables/" + prefix;
        for (int i = 1; i <= cfg.num_replicas; ++i)
        {
            const std::string rname = replicaName(i);
            const std::string tname = tableName(prefix, i);
            std::ostringstream sql;
            sql << "CREATE TABLE sim_db." << tname << " (" << columns_and_indexes_sql << ") "
                << "ENGINE = " << engine_name << "('sim_" << rname << ":" << zk_path << "', '" << rname << "'";
            if (!engine_extra_args.empty())
                sql << ", " << engine_extra_args;
            sql << ")";
            if (!partition_by_sql.empty())
                sql << " PARTITION BY " << partition_by_sql;
            sql << " ORDER BY " << order_by_sql;
            if (!ttl_sql.empty())
                sql << " TTL " << ttl_sql;
            sql << " SETTINGS cleanup_delay_period = " << cfg.cleanup_delay_period
                << ", cleanup_delay_period_random_add = 0"
                << ", old_parts_lifetime = " << cfg.old_parts_lifetime
                << ", merge_selecting_sleep_ms = 50"
                << ", max_merge_selecting_sleep_ms = 200"
                << ", max_postpone_time_for_failed_mutations_ms = 500"
                << ", max_postpone_time_for_failed_replicated_fetches_ms = 500"
                << ", replicated_fetches_http_connection_timeout = 2"
                << ", replicated_fetches_http_send_timeout = 3"
                << ", replicated_fetches_http_receive_timeout = 3";
            if (per_replica_settings_fn)
            {
                const std::string extra = per_replica_settings_fn(i);
                if (!extra.empty())
                    sql << ", " << extra;
            }
            else
            {
                sql << ", min_bytes_for_wide_part = " << cfg.min_bytes_for_wide_part;
            }
            execSQL(sql.str());
        }
        coverage.hit("rmt_tables_created");
    }

    /// Check active part non-overlap + zero-copy safety + byte-identical query output across all replicas
    /// using an arbitrary custom `SELECT` query template containing `{TABLE}` placeholder.
    std::string verifyCustomQueryConvergence(
        const std::string & prefix,
        const std::string & select_template,
        const std::string & label,
        const std::map<std::string, std::string> & read_settings = {})
    {
        {
            std::lock_guard lock(zero_copy_oracle->mu);
            require(zero_copy_oracle->use_after_delete_violations == 0,
                "Zero-copy S3 safety violated (" + label + "): " + zero_copy_oracle->first_violation);
        }

        for (int i = 1; i <= cfg.num_replicas; ++i)
        {
            auto st = getStorage(prefix, i);
            require(st != nullptr, "Missing StorageReplicatedMergeTree on " + replicaName(i));
            auto parts = st->getDataPartsVectorForInternalUsage();
            for (size_t a = 0; a < parts.size(); ++a)
            {
                for (size_t b = a + 1; b < parts.size(); ++b)
                {
                    const auto & pa = parts[a]->info;
                    const auto & pb = parts[b]->info;
                    if (pa.getPartitionId() == pb.getPartitionId())
                    {
                        require(pa.isDisjoint(pb),
                            "RMT_PART_OVERLAP (" + label + ") on " + replicaName(i) + ": active parts "
                            + parts[a]->name + " and " + parts[b]->name + " overlap!");
                    }
                }
            }
        }

        std::map<std::string, std::string> results;
        for (int i = 1; i <= cfg.num_replicas; ++i)
        {
            std::string q = select_template;
            const std::string placeholder = "{TABLE}";
            const std::string fq_table = "sim_db." + tableName(prefix, i);
            for (size_t pos = q.find(placeholder); pos != std::string::npos; pos = q.find(placeholder, pos + fq_table.size()))
                q.replace(pos, placeholder.size(), fq_table);
            results[replicaName(i)] = execSQL(q, read_settings);
        }
        SimRmtOracle::verifyReplicaConvergence(results, label);
        return results.begin()->second;
    }

    std::shared_ptr<DB::StorageReplicatedMergeTree> getStorage(const std::string & prefix, int idx_1based)
    {
        auto db = DB::DatabaseCatalog::instance().getDatabase("sim_db");
        auto tbl = db->tryGetTable(tableName(prefix, idx_1based), global_context);
        return std::dynamic_pointer_cast<DB::StorageReplicatedMergeTree>(tbl);
    }

    /// Insert `rows` into replica `idx_1based`. Returns true if INSERT succeeded (acknowledged),
    /// false if an injected fault / Keeper disconnect caused an exception.
    bool insertRows(
        int idx_1based,
        const std::string & prefix,
        const std::vector<RmtLogicalRow> & rows,
        const std::map<std::string, std::string> & extra_settings = {})
    {
        std::ostringstream sql;
        sql << "INSERT INTO sim_db." << tableName(prefix, idx_1based) << " (part_key, id, val, tag) VALUES ";
        for (size_t i = 0; i < rows.size(); ++i)
        {
            if (i > 0)
                sql << ", ";
            sql << "(" << rows[i].part_key << ", " << rows[i].id << ", " << rows[i].val << ", '" << rows[i].tag << "')";
        }
        try
        {
            execSQL(sql.str(), extra_settings);
            coverage.hit("rmt_inserts_acked");
            return true;
        }
        catch (const std::exception &)
        {
            coverage.hit("rmt_inserts_failed");
            return false;
        }
    }

    void syncAllReplicas(const std::string & prefix, int timeout_ms = 15000)
    {
        for (int i = 1; i <= cfg.num_replicas; ++i)
        {
            const std::string tname = tableName(prefix, i);
            const bool synced = waitUntil(timeout_ms, [&]()
            {
                try
                {
                    execSQL("SYSTEM SYNC REPLICA sim_db." + tname + " STRICT", {{"receive_timeout", "3"}});
                    auto st = getStorage(prefix, i);
                    if (!st)
                        return false;
                    DB::StorageReplicatedMergeTree::ReplicatedStatus status;
                    st->getStatus(status, /*with_zk_fields=*/false);
                    return status.queue.queue_size == 0;
                }
                catch (...)
                {
                    return false;
                }
            }, 50);
            if (!synced)
            {
                std::string qinfo;
                try
                {
                    qinfo = execSQL(
                        "SELECT type, new_part_name, num_tries, is_currently_executing, postpone_reason, last_exception "
                        "FROM system.replication_queue WHERE database = 'sim_db' AND table = '" + tname + "' FORMAT TabSeparated");
                }
                catch (...)
                {
                }
                require(false,
                    "Replica " + replicaName(i) + " failed to sync table " + prefix
                    + " within " + std::to_string(timeout_ms) + "ms; queue:\n" + qinfo);
            }
        }
    }

    std::string readCanonicalTSV(
        int idx_1based,
        const std::string & prefix,
        const std::string & columns_expr = "part_key, id, val, tag",
        bool use_final = false,
        const std::map<std::string, std::string> & extra_settings = {})
    {
        std::string sql = "SELECT " + columns_expr + " FROM sim_db." + tableName(prefix, idx_1based);
        if (use_final)
            sql += " FINAL";
        sql += " ORDER BY part_key, id, val, tag FORMAT TabSeparated";
        return execSQL(sql, extra_settings);
    }

    static std::vector<RmtLogicalRow> parseCanonicalRows(const std::string & tsv)
    {
        std::vector<RmtLogicalRow> out;
        std::istringstream iss(tsv);
        std::string line;
        while (std::getline(iss, line))
        {
            if (line.empty())
                continue;
            std::istringstream ls(line);
            RmtLogicalRow r;
            std::string f1, f2, f3, f4;
            require(std::getline(ls, f1, '\t') && std::getline(ls, f2, '\t')
                && std::getline(ls, f3, '\t') && std::getline(ls, f4),
                "Malformed TSV row: " + line);
            r.part_key = std::stoll(f1);
            r.id = std::stoll(f2);
            r.val = std::stoll(f3);
            r.tag = f4;
            out.push_back(std::move(r));
        }
        return out;
    }

    /// Check active part non-overlap invariant on every replica + zero-copy S3 safety + convergence!
    void verifyClusterInvariants(
        const std::string & prefix,
        const SimRmtOracle * oracle,
        const std::string & label,
        const std::string & columns_expr = "part_key, id, val, tag",
        bool use_final = false,
        const std::map<std::string, std::string> & read_settings = {})
    {
        /// 1. Zero-Copy S3 safety invariant (always checked!).
        {
            std::lock_guard lock(zero_copy_oracle->mu);
            require(zero_copy_oracle->use_after_delete_violations == 0,
                "Zero-copy S3 safety violated (" + label + "): " + zero_copy_oracle->first_violation);
        }

        /// 2. Active part non-overlap invariant on every replica.
        for (int i = 1; i <= cfg.num_replicas; ++i)
        {
            auto st = getStorage(prefix, i);
            require(st != nullptr, "Missing StorageReplicatedMergeTree on " + replicaName(i));
            auto parts = st->getDataPartsVectorForInternalUsage();
            for (size_t a = 0; a < parts.size(); ++a)
            {
                for (size_t b = a + 1; b < parts.size(); ++b)
                {
                    const auto & pa = parts[a]->info;
                    const auto & pb = parts[b]->info;
                    if (pa.getPartitionId() == pb.getPartitionId())
                    {
                        require(pa.isDisjoint(pb),
                            "RMT_PART_OVERLAP (" + label + ") on " + replicaName(i) + ": active parts "
                            + parts[a]->name + " and " + parts[b]->name + " overlap!");
                    }
                }
            }
        }

        /// 3. Byte-identical sorted query results across ALL replicas!
        std::map<std::string, std::string> results;
        for (int i = 1; i <= cfg.num_replicas; ++i)
            results[replicaName(i)] = readCanonicalTSV(i, prefix, columns_expr, use_final, read_settings);
        SimRmtOracle::verifyReplicaConvergence(results, label);

        /// 4. Exact row-level oracle verification (if provided).
        if (oracle)
        {
            const auto rows = parseCanonicalRows(results.begin()->second);
            oracle->verifyExactRows(rows, label);
        }
    }

    /// Corrupt a local data file inside one active part on replica `idx_1based` to test
    /// `CHECK TABLE` / `ReplicatedMergeTreePartCheckThread` corruption detection & peer re-fetch.
    bool corruptOneLocalPartFile(int idx_1based, const std::string & prefix)
    {
        auto st = getStorage(prefix, idx_1based);
        if (!st)
            return false;
        auto parts = st->getDataPartsVectorForInternalUsage();
        if (parts.empty())
            return false;
        auto part = parts.front();
        const std::string full_dir = part->getDataPartStorage().getFullPath();
        if (!std::filesystem::exists(full_dir))
            return false;

        for (const auto & entry : std::filesystem::directory_iterator(full_dir))
        {
            const auto fname = entry.path().filename().string();
            if (entry.is_regular_file() && (fname == "data.bin" || fname.ends_with(".bin")))
            {
                std::fstream fs(entry.path(), std::ios::in | std::ios::out | std::ios::binary);
                if (fs.good())
                {
                    char c = 0;
                    fs.read(&c, 1);
                    c ^= static_cast<char>(0xFF);
                    fs.seekp(0);
                    fs.write(&c, 1);
                    fs.flush();
                    coverage.hit("rmt_parts_corrupted_on_disk");
                    return true;
                }
            }
        }
        return false;
    }

    SimKeeperServer & getKeeper() { return keeper; }
    SimKeeperServer & getAuxKeeper() { return aux_keeper; }
    SimInterserverServer & getInterserver() { return *interserver; }
    SimZeroCopyObjectStorage::OracleState & getZeroCopyOracle() { return *zero_copy_oracle; }
    CoverageTracker & getCoverage() { return coverage; }
    SimRandom & getRng() { return rng; }
    const RmtBuggifyConfig & getConfig() const { return cfg; }
    const std::filesystem::path & getRootDir() const { return root_dir; }

private:
    std::filesystem::path root_dir;
    RmtBuggifyConfig cfg;
    CoverageTracker & coverage;
    SimRandom rng;
    SimKeeperServer keeper;
    SimKeeperServer aux_keeper;
    std::unique_ptr<SimInterserverServer> interserver;
    std::shared_ptr<SimZeroCopyObjectStorage::OracleState> zero_copy_oracle;
    DB::ContextMutablePtr global_context;
    Poco::AutoPtr<Poco::Util::XMLConfiguration> config_ptr;
    std::vector<std::string> replica_names;
    std::atomic<uint64_t> query_seq{0};
    std::atomic<bool> is_shutdown{false};
};

}
