#include <SimCommon.h>
#include <SimRmtCluster.h>
#include <SimRmtFeatureTests.h>
#include <SimRmtScenarios.h>
#include <SimRmtSwarm.h>

#include <Poco/ConsoleChannel.h>
#include <Poco/FormattingChannel.h>
#include <Poco/Logger.h>
#include <Poco/PatternFormatter.h>

#include <filesystem>
#include <iostream>
#include <string>

int main(int argc, char ** argv)
{
    try
    {
        bool ci_mode = false;
        bool swarm_mode = false;
        bool feature_tests = false;
        std::string suite = "ci";
        std::string scenario;
        uint64_t seed = 1001;
        uint64_t seed_offset = 0;
        size_t workers = 0;
        int num_replicas = 3;
        std::filesystem::path state_dir;
        std::filesystem::path output_dir;
        std::filesystem::path junit_xml;
        std::string log_level = "none";

        for (int i = 1; i < argc; ++i)
        {
            const std::string opt = argv[i];
            if (opt == "--help" || opt == "-h")
            {
                std::cout
                    << "ClickHouse ReplicatedMergeTree Deterministic Simulation Test Runner (rmt_sim)\n\n"
                    << "Main modes:\n"
                    << "  --ci                        Run full PR-CI suite (7 subsystem feature tests + 192 parallel 3-replica chaos scenarios across all 8 Replicated*MergeTree variants + 185/185 coverage gate)\n"
                    << "  --swarm --suite <ci|stress> Run parallel multi-seed swarm suite\n"
                    << "  --feature-tests             Run fast in-process RMT subsystem differential & lock tests\n"
                    << "  --scenario <name>           Run one multi-replica chaos scenario (see --list-scenarios)\n"
                    << "  --list-scenarios            Print all available RMT scenario names and exit\n\n"
                    << "Options:\n"
                    << "  --seed <N>                  Deterministic RNG seed (default: 1001)\n"
                    << "  --seed-offset <N>           Seed offset for --ci / --swarm\n"
                    << "  --replicas <N>              Replica count per table (default: 3)\n"
                    << "  --workers <N>               Parallel child processes for --ci / --swarm\n"
                    << "  --state-dir <path>          Working directory for single-scenario run\n"
                    << "  --output <path>             Output directory for --ci / --swarm\n"
                    << "  --junit-xml <path>          JUnit XML report path\n"
                    << "  --log-level <level>         ClickHouse Poco log level (default: none)\n";
                return 0;
            }
            else if (opt == "--list-scenarios")
            {
                for (const auto & s : rmt_sim::getAllRmtScenarioNames())
                    std::cout << s << '\n';
                return 0;
            }
            else if (opt == "--ci")
            {
                ci_mode = true;
                suite = "ci";
            }
            else if (opt == "--swarm")
            {
                swarm_mode = true;
            }
            else if (opt == "--suite" && i + 1 < argc)
            {
                suite = argv[++i];
            }
            else if (opt == "--feature-tests")
            {
                feature_tests = true;
            }
            else if (opt == "--scenario" && i + 1 < argc)
            {
                scenario = argv[++i];
            }
            else if (opt == "--seed" && i + 1 < argc)
            {
                seed = std::stoull(argv[++i]);
            }
            else if (opt == "--seed-offset" && i + 1 < argc)
            {
                seed_offset = std::stoull(argv[++i]);
            }
            else if (opt == "--replicas" && i + 1 < argc)
            {
                num_replicas = std::stoi(argv[++i]);
            }
            else if (opt == "--workers" && i + 1 < argc)
            {
                workers = std::stoull(argv[++i]);
            }
            else if (opt == "--state-dir" && i + 1 < argc)
            {
                state_dir = argv[++i];
            }
            else if (opt == "--output" && i + 1 < argc)
            {
                output_dir = argv[++i];
            }
            else if (opt == "--junit-xml" && i + 1 < argc)
            {
                junit_xml = argv[++i];
            }
            else if (opt == "--log-level" && i + 1 < argc)
            {
                log_level = argv[++i];
            }
            else
            {
                throw std::runtime_error("Unknown or incomplete option: " + opt);
            }
        }

        if (log_level != "none")
        {
            Poco::AutoPtr<Poco::ConsoleChannel> console_chan(new Poco::ConsoleChannel(std::cerr));
            Poco::AutoPtr<Poco::PatternFormatter> formatter(new Poco::PatternFormatter("%p [%s]: %t"));
            Poco::AutoPtr<Poco::FormattingChannel> fmt_chan(new Poco::FormattingChannel(formatter, console_chan));
            Poco::Logger::root().setChannel(fmt_chan);
            Poco::Logger::root().setLevel(log_level);
        }
        else
        {
            Poco::Logger::root().setLevel("none");
        }

        if (ci_mode || swarm_mode)
        {
            if (output_dir.empty())
                output_dir = std::filesystem::path("tmp") / ("rmt_sim_" + suite);
            return rmt_sim::SimRmtSwarmRunner::run(argv[0], suite, output_dir, workers, seed_offset, junit_xml);
        }

        if (feature_tests)
        {
            rmt_sim::runRmtFeatureTests(seed);
            return 0;
        }

        if (scenario.empty())
            scenario = "basic-convergence";
        if (state_dir.empty())
            state_dir = std::filesystem::path("tmp") / ("rmt_sim_" + scenario + "_s" + std::to_string(seed));

        rmt_sim::CoverageTracker coverage;
        rmt_sim::SimRandom rng(seed);
        rmt_sim::RmtBuggifyConfig cfg;
        cfg.seed = seed;
        cfg.num_replicas = num_replicas;
        cfg.initializeForScenario(rng, scenario);

        rmt_sim::SimRmtCluster cluster(state_dir, cfg, coverage);
        rmt_sim::runScenarioByName(cluster, scenario);
        cluster.shutdown();

        for (const auto & [k, v] : coverage.snapshot())
            std::cout << "COVERAGE " << k << " " << v << '\n';
        std::cout << "PASS rmt-scenario: " << scenario << '\n';
        return 0;
    }
    catch (const std::exception & e)
    {
        std::cerr << "FAIL " << e.what() << '\n';
        return 1;
    }
}
