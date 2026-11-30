#pragma once

#include <SimCommon.h>

#include <Interpreters/Context.h>
#include <Interpreters/InterserverIOHandler.h>
#include <Server/HTTP/HTTPContext.h>
#include <Server/HTTP/HTTPRequestHandler.h>
#include <Server/HTTP/HTTPRequestHandlerFactory.h>
#include <Server/HTTP/HTTPServer.h>
#include <Server/HTTP/HTTPServerRequest.h>
#include <Server/HTTP/HTTPServerResponse.h>
#include <Server/IServer.h>
#include <Server/InterserverIOHTTPHandler.h>
#include <IO/WriteBufferFromString.h>
#include <IO/WriteHelpers.h>

#include <Poco/Net/HTTPServerParams.h>
#include <Poco/Net/ServerSocket.h>
#include <Poco/Net/SocketAddress.h>
#include <Poco/ThreadPool.h>
#include <Poco/URI.h>
#include <Poco/Util/LayeredConfiguration.h>
#include <Poco/Util/MapConfiguration.h>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>

namespace rmt_sim
{

/// Fault-injecting loopback `InterserverIOHTTPHandler` server for `DataPartsExchange` part fetches.
/// Wraps ClickHouse's real `InterserverIOHTTPHandler` so we can deterministically inject:
/// - asymmetric replica network partitions (503 for a blocked source replica),
/// - transient HTTP 500 fetch errors,
/// - mid-stream truncated HTTP responses (testing checksum/size validation and `tmp_fetch_*` cleanup).
class SimInterserverServer
{
public:
    SimInterserverServer(DB::ContextMutablePtr global_context_, uint64_t seed, CoverageTracker & coverage_)
        : global_context(std::move(global_context_))
        , rng(seed ^ 0xD6E8FEB86659FD93ULL)
        , coverage(coverage_)
        , pool(2, 24)
        , layered_config(new Poco::Util::LayeredConfiguration())
    {
        Poco::AutoPtr<Poco::Util::MapConfiguration> empty_cfg(new Poco::Util::MapConfiguration());
        layered_config->add(empty_cfg);
        sim_server = std::make_unique<MiniServer>(*this);

        Poco::Net::ServerSocket sock(Poco::Net::SocketAddress("127.0.0.1", 0));
        port = sock.address().port();

        auto http_ctx = std::make_shared<MiniHTTPContext>();
        auto factory = std::make_shared<HandlerFactory>(*this);
        Poco::Net::HTTPServerParams::Ptr params = new Poco::Net::HTTPServerParams();
        params->setMaxThreads(16);

        http_server = std::make_unique<DB::HTTPServer>(http_ctx, factory, pool, sock, params);
        http_server->start();
    }

    ~SimInterserverServer()
    {
        stop();
    }

    uint16_t getPort() const { return port; }

    void stop()
    {
        if (stopped.exchange(true))
            return;
        if (http_server)
        {
            http_server->stopAll(/*abort_current=*/true);
            http_server.reset();
        }
    }

    void configureFaults(double http_500_prob_, double truncate_prob_)
    {
        std::lock_guard lock(fault_mu);
        http_500_prob = http_500_prob_;
        truncate_prob = truncate_prob_;
    }

    void clearFaults()
    {
        std::lock_guard lock(fault_mu);
        http_500_prob = 0.0;
        truncate_prob = 0.0;
        blocked_source_replicas.clear();
        blocked_part_names.clear();
        on_blocked_part_hook = nullptr;
    }

    void setOnBlockedPartHook(std::function<void(const std::string &)> hook)
    {
        std::lock_guard lock(fault_mu);
        on_blocked_part_hook = std::move(hook);
    }

    void setSourceReplicaBlocked(const std::string & replica_name, bool blocked)
    {
        std::lock_guard lock(fault_mu);
        if (blocked)
            blocked_source_replicas.insert(replica_name);
        else
            blocked_source_replicas.erase(replica_name);
    }

    void setPartFetchBlocked(const std::string & part_name, bool blocked)
    {
        std::lock_guard lock(fault_mu);
        if (blocked)
            blocked_part_names.insert(part_name);
        else
            blocked_part_names.erase(part_name);
    }

private:
    class MiniServer final : public DB::IServer
    {
    public:
        explicit MiniServer(SimInterserverServer & owner_)
            : owner(owner_)
        {
        }

        Poco::Util::LayeredConfiguration & config() const override { return *owner.layered_config; }
        Poco::Logger & logger() const override { return Poco::Logger::get("SimInterserverServer"); }
        DB::ContextMutablePtr context() const override { return owner.global_context; }
        bool isCancelled() const override { return owner.stopped.load(); }

    private:
        SimInterserverServer & owner;
    };

    struct MiniHTTPContext final : public DB::IHTTPContext
    {
        uint64_t getMaxHstsAge() const override { return 0; }
        uint64_t getMaxUriSize() const override { return 65536; }
        uint64_t getMaxFields() const override { return 1000; }
        uint64_t getMaxFieldNameSize() const override { return 4096; }
        uint64_t getMaxFieldValueSize() const override { return 16384; }
        uint64_t getMaxRequestHeaderSize() const override { return 65536; }
        Poco::Timespan getHeadersReadTimeout() const override { return Poco::Timespan(10, 0); }
        Poco::Timespan getReceiveTimeout() const override { return Poco::Timespan(10, 0); }
        Poco::Timespan getSendTimeout() const override { return Poco::Timespan(10, 0); }
    };

    enum class FetchFault
    {
        None,
        Blocked,
        Http500,
        Truncate,
    };

    FetchFault decideFetchFault(const std::string & uri_str, std::function<void(const std::string &)> & out_hook, std::string & out_matched_part)
    {
        std::lock_guard lock(fault_mu);
        for (const auto & r : blocked_source_replicas)
        {
            if (uri_str.find("/replicas/" + r) != std::string::npos
                || uri_str.find("%2Freplicas%2F" + r) != std::string::npos)
                return FetchFault::Blocked;
        }
        for (const auto & p : blocked_part_names)
        {
            if (uri_str.find("part=" + p) != std::string::npos)
            {
                out_hook = on_blocked_part_hook;
                out_matched_part = p;
                return FetchFault::Http500;
            }
        }
        if (http_500_prob > 0.0 && rng.chance(http_500_prob))
            return FetchFault::Http500;
        if (truncate_prob > 0.0 && rng.chance(truncate_prob))
            return FetchFault::Truncate;
        return FetchFault::None;
    }

    class FaultyInterserverHandler final : public DB::HTTPRequestHandler
    {
    public:
        explicit FaultyInterserverHandler(SimInterserverServer & owner_)
            : owner(owner_)
            , inner(*owner_.sim_server)
        {
        }

        void handleRequest(
            DB::HTTPServerRequest & request,
            DB::HTTPServerResponse & response,
            const ProfileEvents::Event & write_event) override
        {
            const std::string uri = request.getURI();
            std::function<void(const std::string &)> hook;
            std::string matched_part;
            const FetchFault fault = owner.decideFetchFault(uri, hook, matched_part);
            if (hook)
                hook(matched_part);
            if (fault == FetchFault::Blocked)
            {
                owner.coverage.hit("interserver_fetches_blocked");
                response.setStatusAndReason(Poco::Net::HTTPResponse::HTTP_SERVICE_UNAVAILABLE);
                auto out = response.send();
                const std::string msg = "sim_interserver: source replica partitioned";
                out->write(msg.data(), msg.size());
                out->finalize();
                return;
            }
            if (fault == FetchFault::Http500)
            {
                owner.coverage.hit("interserver_fetches_500");
                response.setStatusAndReason(Poco::Net::HTTPResponse::HTTP_INTERNAL_SERVER_ERROR);
                auto out = response.send();
                const std::string msg = "sim_interserver: injected HTTP 500 fetch fault";
                out->write(msg.data(), msg.size());
                out->finalize();
                return;
            }
            if (fault == FetchFault::Truncate)
            {
                owner.coverage.hit("interserver_fetches_truncated");
                /// Send HTTP 200 with a short truncated body (invalid part payload) and close connection!
                response.setKeepAlive(false);
                response.setStatusAndReason(Poco::Net::HTTPResponse::HTTP_OK);
                response.setContentLength(4096);
                auto out = response.send();
                const std::string partial(64, '\x5A');
                out->write(partial.data(), static_cast<std::streamsize>(partial.size()));
                out->next();
                return;
            }

            owner.coverage.hit("interserver_fetches_ok");
            inner.handleRequest(request, response, write_event);
        }

    private:
        SimInterserverServer & owner;
        DB::InterserverIOHTTPHandler inner;
    };

    class HandlerFactory final : public DB::HTTPRequestHandlerFactory
    {
    public:
        explicit HandlerFactory(SimInterserverServer & owner_)
            : owner(owner_)
        {
        }

        std::unique_ptr<DB::HTTPRequestHandler> createRequestHandler(const DB::HTTPServerRequest &) override
        {
            return std::make_unique<FaultyInterserverHandler>(owner);
        }

    private:
        SimInterserverServer & owner;
    };

    DB::ContextMutablePtr global_context;
    SimRandom rng;
    CoverageTracker & coverage;
    Poco::ThreadPool pool;
    Poco::AutoPtr<Poco::Util::LayeredConfiguration> layered_config;
    std::unique_ptr<MiniServer> sim_server;
    std::unique_ptr<DB::HTTPServer> http_server;
    uint16_t port = 0;

    std::mutex fault_mu;
    double http_500_prob = 0.0;
    double truncate_prob = 0.0;
    std::set<std::string> blocked_source_replicas;
    std::set<std::string> blocked_part_names;
    std::function<void(const std::string &)> on_blocked_part_hook;
    std::atomic<bool> stopped{false};
};

}
