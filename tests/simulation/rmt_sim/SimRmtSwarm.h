#pragma once

#include <SimCommon.h>
#include <SimRmtScenarios.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

namespace rmt_sim
{

/// Pure C++ POSIX multi-process parallel runner for `rmt_sim --ci` and `--swarm`.
/// Runs `--feature-tests` plus all multi-replica chaos scenarios in isolated child processes
/// (preventing cross-scenario global Context/Catalog state bleed), aggregates `SOMETIMES`
/// coverage counters, enforces the coverage gate, and emits a standard JUnit XML report.
class SimRmtSwarmRunner
{
public:
    struct CheckResult
    {
        std::string name;
        bool passed = false;
        int signal_num = 0;
        double elapsed_s = 0.0;
        std::string error;
        std::map<std::string, uint64_t> coverage;
    };

    static std::string xmlEscape(const std::string & s)
    {
        std::string out;
        out.reserve(s.size());
        for (char c : s)
        {
            if (c == '&')
                out += "&amp;";
            else if (c == '<')
                out += "&lt;";
            else if (c == '>')
                out += "&gt;";
            else if (c == '"')
                out += "&quot;";
            else if (c == '\'')
                out += "&apos;";
            else
                out.push_back(c);
        }
        return out;
    }

    static std::map<std::string, uint64_t> parseCoverageLines(const std::string & stdout_text)
    {
        std::map<std::string, uint64_t> cov;
        std::istringstream iss(stdout_text);
        std::string line;
        while (std::getline(iss, line))
        {
            if (line.rfind("COVERAGE ", 0) == 0)
            {
                std::istringstream ls(line.substr(9));
                std::string k;
                uint64_t v = 0;
                if (ls >> k >> v)
                    cov[k] += v;
            }
        }
        return cov;
    }

    static std::string extractFailLine(const std::string & stderr_text, const std::string & stdout_text)
    {
        const std::string & src = stderr_text.empty() ? stdout_text : stderr_text;
        std::istringstream iss(src);
        std::string line;
        std::string last_non_empty;
        std::string fail_line;
        while (std::getline(iss, line))
        {
            if (line.empty())
                continue;
            last_non_empty = line;
            if (line.rfind("FAIL ", 0) == 0)
                fail_line = line;
        }
        return fail_line.empty() ? last_non_empty : fail_line;
    }

    static int run(
        const std::string & self_exe,
        const std::string & suite,
        const std::filesystem::path & output_dir,
        size_t max_workers,
        uint64_t seed_offset,
        const std::filesystem::path & junit_xml_path)
    {
        if (max_workers == 0)
        {
            const unsigned hc = std::thread::hardware_concurrency();
            max_workers = std::clamp<size_t>(hc == 0 ? 4 : hc / 2, 2, 8);
        }

        const auto wall_start = std::chrono::steady_clock::now();
        const auto work_dir = output_dir / "work";
        std::filesystem::create_directories(work_dir);

        struct TaskSpec
        {
            std::string name;
            std::vector<std::string> args;
            std::string pass_marker;
        };

        std::vector<TaskSpec> tasks;
        tasks.push_back(TaskSpec{
            "rmt-feature-tests",
            {"--feature-tests", "--seed", std::to_string(100 + seed_offset)},
            "PASS rmt-sim-feature-tests",
        });

        const auto & scenarios = getAllRmtScenarioNames();
        const size_t seeds_per_scenario = (suite == "stress") ? 3 : 1;
        for (size_t s = 0; s < seeds_per_scenario; ++s)
        {
            for (size_t i = 0; i < scenarios.size(); ++i)
            {
                const uint64_t seed = 1001 + s * 100 + i + seed_offset;
                const std::string tname = (seeds_per_scenario == 1)
                    ? ("rmt-" + scenarios[i])
                    : ("rmt-" + scenarios[i] + "_s" + std::to_string(seed));
                const auto sdir = work_dir / ("state_" + tname);
                tasks.push_back(TaskSpec{
                    tname,
                    {"--scenario", scenarios[i], "--seed", std::to_string(seed), "--state-dir", sdir.string()},
                    "PASS rmt-scenario: " + scenarios[i],
                });
            }
        }

        struct ActiveChild
        {
            pid_t pid = 0;
            size_t idx = 0;
            std::filesystem::path out_file;
            std::filesystem::path err_file;
            std::chrono::steady_clock::time_point started;
        };

        std::vector<CheckResult> results(tasks.size());
        std::map<pid_t, ActiveChild> active;
        size_t next_idx = 0;

        auto read_file = [](const std::filesystem::path & p) -> std::string
        {
            std::ifstream in(p);
            return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        };

        while (next_idx < tasks.size() || !active.empty())
        {
            while (next_idx < tasks.size() && active.size() < max_workers)
            {
                const size_t idx = next_idx++;
                const auto & t = tasks[idx];
                const auto out_file = work_dir / ("out_" + t.name + ".log");
                const auto err_file = work_dir / ("err_" + t.name + ".log");

                std::vector<std::string> argv_storage;
                argv_storage.push_back(self_exe);
                for (const auto & a : t.args)
                    argv_storage.push_back(a);

                const pid_t pid = fork();
                if (pid < 0)
                    throw std::runtime_error("SimRmtSwarmRunner: fork() failed");
                if (pid == 0)
                {
                    FILE * fo = fopen(out_file.c_str(), "w");
                    FILE * fe = fopen(err_file.c_str(), "w");
                    if (fo)
                    {
                        dup2(fileno(fo), STDOUT_FILENO);
                        fclose(fo);
                    }
                    if (fe)
                    {
                        dup2(fileno(fe), STDERR_FILENO);
                        fclose(fe);
                    }
                    std::vector<char *> c_argv;
                    c_argv.reserve(argv_storage.size() + 1);
                    for (auto & s : argv_storage)
                        c_argv.push_back(s.data());
                    c_argv.push_back(nullptr);
                    execv(self_exe.c_str(), c_argv.data());
                    _exit(127);
                }
                active[pid] = ActiveChild{pid, idx, out_file, err_file, std::chrono::steady_clock::now()};
            }

            int status = 0;
            const pid_t done_pid = waitpid(-1, &status, WNOHANG);
            if (done_pid == 0)
            {
                const auto now = std::chrono::steady_clock::now();
                for (const auto & [apid, achild] : active)
                {
                    if (std::chrono::duration<double>(now - achild.started).count() > 65.0)
                        ::kill(apid, SIGKILL);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                continue;
            }
            if (done_pid < 0)
                break;
            auto it = active.find(done_pid);
            if (it == active.end())
                continue;
            const auto child = it->second;
            active.erase(it);

            const auto out_text = read_file(child.out_file);
            const auto err_text = read_file(child.err_file);
            const double elapsed_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - child.started).count();
            const int sig = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
            const int exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
            const bool ok = (sig == 0 && exit_code == 0 && out_text.find(tasks[child.idx].pass_marker) != std::string::npos);

            CheckResult cr;
            cr.name = tasks[child.idx].name;
            cr.passed = ok;
            cr.signal_num = sig;
            cr.elapsed_s = elapsed_s;
            cr.coverage = parseCoverageLines(out_text);
            if (!ok)
            {
                if (sig != 0)
                    cr.error = "killed by signal " + std::to_string(sig);
                else
                    cr.error = extractFailLine(err_text, out_text);
            }
            results[child.idx] = std::move(cr);
        }

        std::map<std::string, uint64_t> total_cov;
        for (const auto & r : results)
        {
            for (const auto & [k, v] : r.coverage)
                total_cov[k] += v;
            if (r.passed)
            {
                std::cout << "[PASS] " << r.name << " (" << std::fixed << std::setprecision(2) << r.elapsed_s << "s)\n";
            }
            else
            {
                std::cerr << "[FAIL] " << r.name << " (" << std::fixed << std::setprecision(2) << r.elapsed_s
                          << "s): " << r.error << '\n';
            }
        }

        /// Mandatory `SOMETIMES` coverage gate across RMT features and injected faults!
        const std::vector<std::string> required_cov = {
            "rmt_tables_created",
            "rmt_inserts_acked",
            "rmt_merges_completed",
            "rmt_mutations_completed",
            "rmt_alters_completed",
            "rmt_partition_ops_completed",
            "rmt_replace_partition_ops",
            "rmt_replica_crash_restarts",
            "rmt_quorum_writes_verified",
            "keeper_ambiguous_commits",
            "keeper_session_expirations",
            "keeper_partitions",
            "interserver_fetches_ok",
            "interserver_fetches_500",
            "interserver_fetches_truncated",
            "zero_copy_s3_writes",
            "zero_copy_s3_reads",
            "rmt_replacing_verified",
            "rmt_coalescing_verified",
            "rmt_summing_verified",
            "rmt_aggregating_verified",
            "rmt_collapsing_verified",
            "rmt_versioned_collapsing_verified",
            "rmt_graphite_verified",
            "rmt_lightweight_ops_proj_ttl_verified",
            "rmt_mixed_format_dedup_verified",
            "rmt_chaos_patch_proj_verified",
            "rmt_chaos_variants_merges_verified",
            "rmt_chaos_schema_alter_verified",
            "rmt_chaos_zero_copy_patch_verified",
            "rmt_lifecycle_truncate_rename_drop_verified",
            "rmt_seq_consistency_verified",
            "rmt_ttl_advanced_verified",
            "rmt_materialized_kill_mutation_verified",
            "rmt_fetch_part_system_controls_verified",
            "rmt_chaos_all_engines_storm_verified",
            "rmt_system_restore_replica_verified",
            "rmt_mv_cascades_dedup_verified",
            "rmt_complex_types_verified",
            "rmt_tiered_volumes_verified",
            "rmt_reverse_key_codecs_skip_idx_verified",
            "rmt_chaos_complex_mv_tiered_verified",
            "rmt_apply_mask_patches_alter_verified",
            "rmt_sample_pk_constraints_verified",
            "rmt_backup_restore_verified",
            "rmt_empty_parts_zero_row_merges_verified",
            "rmt_database_replicated_ddl_verified",
            "rmt_chaos_alter_backup_empty_verified",
            "rmt_dedup_window_token_verified",
            "rmt_zero_copy_replace_fetch_backup_verified",
            "rmt_projection_index_alter_verified",
            "rmt_alter_type_conversion_verified",
            "rmt_detach_attach_evolved_schema_verified",
            "rmt_chaos_dedup_token_type_pidx_verified",
            "rmt_patch_parts_replace_move_verified",
            "rmt_exchange_tables_clone_verified",
            "rmt_prewhere_qcc_final_diff_verified",
            "rmt_composite_partition_keys_verified",
            "rmt_multigranule_vertical_patches_verified",
            "rmt_chaos_multigranule_verified",
            "rmt_nullable_sorting_keys_verified",
            "rmt_column_statistics_verified",
            "rmt_recompress_ttl_sends_verified",
            "rmt_drop_part_forget_sync_verified",
            "rmt_deduplicate_by_columns_verified",
            "rmt_chaos_nullable_stats_sends_verified",
            "rmt_partition_scoped_chained_muts_verified",
            "rmt_subquery_mutations_verified",
            "rmt_compact_to_wide_granularity_bytes_verified",
            "rmt_multi_rule_ttl_verified",
            "rmt_materialized_3hop_patch_ttl_verified",
            "rmt_chaos_subquery_mat3hop_verified",
            "rmt_part_moves_between_shards_verified",
            "rmt_encrypted_and_jbod_verified",
            "rmt_autonomous_bg_merges_cleanup_verified",
            "rmt_refreshable_mv_modify_query_verified",
            "rmt_lwu_parallel_modes_seq_consistency_verified",
            "rmt_chaos_encrypted_jbod_shard_lwu_verified",
            "rmt_sparse_serialization_patches_verified",
            "rmt_minmax_count_trivial_count_verified",
            "rmt_parallel_multisink_mv_dedup_verified",
            "rmt_fetch_part_cross_variant_move_verified",
            "rmt_ephemeral_default_alias_reorder_verified",
            "rmt_chaos_sparse_minmax_ephemeral_verified",
            "rmt_insert_quorum_auto_verified",
            "rmt_virtual_columns_invariants_verified",
            "rmt_ttl_only_drop_and_disk_ttl_verified",
            "rmt_hetero_attach_and_proj_modes_verified",
            "rmt_vertical_c2w_and_caches_verified",
            "rmt_chaos_quorum_auto_vcol_vc2w_verified",
            "rmt_log_truncation_clone_verified",
            "rmt_dedup_merge_proj_modes_verified",
            "rmt_leader_election_failover_verified",
            "rmt_async_insert_dedup_flush_verified",
            "rmt_modify_sample_by_idx_ops_verified",
            "rmt_chaos_logtrunc_async_dedup_proj_verified",
            "rmt_apply_mutations_on_fly_verified",
            "rmt_rename_drop_patch_reuse_verified",
            "rmt_lightweight_delete_modes_verified",
            "rmt_buffer_engine_flush_verified",
            "rmt_check_table_detailed_and_throttling_verified",
            "rmt_chaos_onfly_lwd_buffer_verified",
            "rmt_mergetree_settings_alter_reset_verified",
            "rmt_replacing_patches_ttl_cleanup_verified",
            "rmt_agg_coalescing_alters_backup_verified",
            "rmt_collapsing_versioned_ttl_mut_verified",
            "rmt_chaos_all_8_variants_grand_storm_verified",
            "rmt_alter_remove_attrs_and_order_by_verified",
            "rmt_zero_copy_lifecycle_refcounts_verified",
            "rmt_final_prewhere_array_join_diff_verified",
            "rmt_freeze_shadow_metadata_version_verified",
            "rmt_part_uuids_merges_mutations_fetches_verified",
            "rmt_chaos_zc_alter_remove_final_uuids_verified",
            "rmt_single_replica_merge_strategy_verified",
            "rmt_implicit_minmax_indices_alters_verified",
            "rmt_graphite_deep_mutations_ttl_backup_verified",
            "rmt_mixed_compact_wide_projections_mutations_verified",
            "rmt_system_restart_replica_and_sync_strict_verified",
            "rmt_chaos_single_replica_merge_minmax_restart_verified",
            "rmt_fetches_min_part_level_timeout_verified",
            "rmt_mixed_alter_settings_comments_columns_verified",
            "rmt_ttl_3tier_recompress_volume_delete_verified",
            "rmt_pk_prefix_secondary_sorting_and_extend_verified",
            "rmt_sync_mode_3_active_only_and_kill_mutation_verified",
            "rmt_zero_copy_s3_patches_ttl_dedup_verified",
            "rmt_chaos_storm_20_minlevel_sync3_zc_patches_verified",
            "rmt_alter_modify_remove_table_and_col_ttl_verified",
            "rmt_nullable_lowcardinality_partition_keys_verified",
            "rmt_dedup_by_except_variants_and_projections_verified",
            "rmt_mv_parallel_view_processing_and_schema_evolve_verified",
            "rmt_detach_attach_part_dedup_and_parallel_quorum_verified",
            "rmt_chaos_storm_21_nullable_part_mv_ttl_verified",
            "rmt_vertical_merge_mixed_granularity_verified",
            "rmt_skip_index_all_types_differential_verified",
            "rmt_system_stop_start_all_controls_verified",
            "rmt_projections_agg_order_mutations_verified",
            "rmt_zero_copy_s3_move_freeze_truncate_verified",
            "rmt_chaos_storm_22_vertical_skip_controls_proj_verified",
            "rmt_auxiliary_zk_isolated_cluster_verified",
            "rmt_four_variants_backup_restore_incremental_verified",
            "rmt_dedup_token_async_drop_replace_verified",
            "rmt_min_age_force_merge_partition_only_verified",
            "rmt_column_dep_graph_alter_materialize_verified",
            "rmt_chaos_storm_23_dual_keeper_dedup_backup_verified",
            "rmt_mv_3stage_cascade_modify_query_verified",
            "rmt_detach_attach_table_permanent_catchup_verified",
            "rmt_complex_subcolumns_mutations_patches_verified",
            "rmt_outdated_parts_gc_and_max_parts_total_verified",
            "rmt_parallel_quorum_auto_faults_verified",
            "rmt_chaos_storm_24_detach_table_subcols_quorum_mv_verified",
            "rmt_modify_order_by_ttl_3_variants_verified",
            "rmt_drop_detached_all_and_check_table_part_verified",
            "rmt_prewhere_skip_idx_final_onfly_verified",
            "rmt_clone_as_create_as_exchange_alters_verified",
            "rmt_zero_copy_s3_compact_wide_mut_ttl_verified",
            "rmt_chaos_storm_25_prewhere_onfly_zc_ttl_verified",
            "rmt_fetch_partition_merge_retry_no_dup_verified",
            "rmt_replacing_cleanup_is_deleted_mut_ttl_verified",
            "rmt_vcol_coalescing_skip_idx_verified",
            "rmt_database_replicated_ddl_partition_ops_verified",
            "rmt_tiered_ttl_move_disk_volume_faults_verified",
            "rmt_constraints_check_assume_sample_by_verified",
            "rmt_chaos_storm_26_replacing_cleanup_tiered_constr_verified",
            "rmt_part_check_thread_auto_repair_verified",
            "rmt_wait_loading_parts_and_async_marks_verified",
            "rmt_ttl_group_by_variants_verified",
            "rmt_dynamic_settings_modify_reset_lifecycle_verified",
            "rmt_freeze_shadow_attach_workflow_verified",
            "rmt_chaos_storm_27_part_check_ttl_groupby_freeze_verified",
            "rmt_failed_quorum_recovery_and_dedup_cleanup_verified",
            "rmt_empty_part_instead_of_lost_recovery_verified",
            "rmt_multi_freeze_unfreeze_zc_refcounts_verified",
            "rmt_alter_codecs_across_variants_verified",
            "rmt_chaos_storm_28_quorum_freeze_codecs_verified",
            "rmt_attach_replace_partition_cross_zk_verified",
            "rmt_projections_lifecycle_with_ttl_patches_verified",
            "rmt_variants_empty_parts_and_mutations_verified",
            "rmt_asymmetric_compact_wide_fetch_mutations_verified",
            "rmt_all_sync_replica_modes_verified",
            "rmt_chaos_storm_29_cross_zk_proj_empty_parts_verified",
            "rmt_mv_agg_join_modify_query_verified",
            "rmt_dedup_window_seconds_and_drop_reinsert_verified",
            "rmt_multi_col_ttl_and_recompress_where_verified",
            "rmt_drop_replica_and_recreate_same_name_verified",
            "rmt_chaos_storm_30_col_ttl_mv_faults_verified",
        };
        std::vector<std::string> missing_cov;
        for (const auto & key : required_cov)
        {
            if (total_cov[key] == 0)
                missing_cov.push_back(key);
        }
        const bool cov_ok = missing_cov.empty();
        std::string cov_err;
        if (!cov_ok)
        {
            cov_err = "Missing required RMT coverage features:";
            for (const auto & m : missing_cov)
                cov_err += " " + m;
        }
        results.push_back(CheckResult{"rmt-feature-coverage-gate", cov_ok, 0, 0.0, cov_err, {}});
        if (cov_ok)
            std::cout << "[PASS] rmt-feature-coverage-gate (" << required_cov.size() << "/" << required_cov.size() << " features hit)\n";
        else
            std::cerr << "[FAIL] rmt-feature-coverage-gate: " << cov_err << '\n';

        const double total_wall_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - wall_start).count();
        size_t total_failures = 0;
        for (const auto & r : results)
            if (!r.passed)
                ++total_failures;

        const auto xml_path = junit_xml_path.empty() ? (output_dir / "junit.xml") : junit_xml_path;
        {
            std::ofstream xout(xml_path);
            xout << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                 << "<testsuite name=\"rmt_sim_" << xmlEscape(suite) << "\" tests=\"" << results.size()
                 << "\" failures=\"" << total_failures << "\" time=\"" << std::fixed << std::setprecision(3) << total_wall_s << "\">\n";
            for (const auto & r : results)
            {
                xout << "  <testcase name=\"" << xmlEscape(r.name) << "\" time=\"" << std::fixed << std::setprecision(3) << r.elapsed_s << "\"";
                if (r.passed)
                {
                    xout << "/>\n";
                }
                else
                {
                    xout << "><failure message=\"" << xmlEscape(r.error) << "\">" << xmlEscape(r.error) << "</failure></testcase>\n";
                }
            }
            xout << "</testsuite>\n";
        }

        std::cout << "\n=== RMT SIM SUMMARY (" << suite << "): " << (results.size() - total_failures) << "/"
                  << results.size() << " passed in " << std::fixed << std::setprecision(2) << total_wall_s << "s ===\n";
        return total_failures == 0 ? 0 : 1;
    }
};

}
