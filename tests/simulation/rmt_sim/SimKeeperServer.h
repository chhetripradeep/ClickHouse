#pragma once

#include <SimCommon.h>

#include <Common/ConcurrentBoundedQueue.h>
#include <Common/OpenTelemetryTraceContext.h>
#include <Common/ZooKeeper/ZooKeeperCommon.h>
#include <Common/ZooKeeper/ZooKeeperConstants.h>
#include <Common/ZooKeeper/ZooKeeperIO.h>
#include <Compression/CompressedReadBuffer.h>
#include <Compression/CompressedWriteBuffer.h>
#include <Compression/CompressionFactory.h>
#include <Coordination/CoordinationSettings.h>
#include <Coordination/KeeperContext.h>
#include <Coordination/KeeperStorage.h>
#include <IO/ReadBufferFromPocoSocket.h>
#include <IO/WriteBufferFromPocoSocket.h>
#include <Server/TCPServer.h>
#include <Server/TCPServerConnectionFactory.h>
#include <base/scope_guard.h>

#include <Poco/Net/ServerSocket.h>
#include <Poco/Net/SocketAddress.h>
#include <Poco/Net/StreamSocket.h>
#include <Poco/Net/TCPServerConnection.h>
#include <Poco/Net/TCPServerParams.h>
#include <Poco/ThreadPool.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace rmt_sim
{

/// Fault-injecting deterministic in-process ZooKeeper wire-protocol server backed by REAL `DB::KeeperStorage`.
/// Exposes one ephemeral loopback port per simulated RMT replica so every RPC is attributed to its exact
/// replica, allowing deterministic per-replica session expiry, network partitions, pre-commit drops,
/// and lethal ambiguous commits (commit in `KeeperStorage` then drop TCP before replying -> `ZCONNECTIONLOSS`).
class SimKeeperServer
{
public:
    struct ConnectionState
    {
        std::string replica_name;
        int64_t session_id = 0;
        int sock_fd = -1;
        int wake_pipe[2] = {-1, -1};
        std::atomic<bool> closed{false};
        std::mutex resp_mu;
        std::vector<Coordination::ZooKeeperResponsePtr> pending_responses;

        ConnectionState(std::string replica_, int fd_)
            : replica_name(std::move(replica_))
            , sock_fd(fd_)
        {
            if (::pipe(wake_pipe) != 0)
            {
                wake_pipe[0] = -1;
                wake_pipe[1] = -1;
            }
        }

        ~ConnectionState()
        {
            if (wake_pipe[0] >= 0)
                ::close(wake_pipe[0]);
            if (wake_pipe[1] >= 0)
                ::close(wake_pipe[1]);
        }

        void pushResponse(Coordination::ZooKeeperResponsePtr resp)
        {
            if (closed.load(std::memory_order_acquire))
                return;
            {
                std::lock_guard lock(resp_mu);
                pending_responses.push_back(std::move(resp));
            }
            if (wake_pipe[1] >= 0)
            {
                uint8_t b = 1;
                [[maybe_unused]] ssize_t n = ::write(wake_pipe[1], &b, 1);
            }
        }

        void abortSocket()
        {
            closed.store(true, std::memory_order_release);
            if (sock_fd >= 0)
                ::shutdown(sock_fd, SHUT_RDWR);
            if (wake_pipe[1] >= 0)
            {
                uint8_t b = 1;
                [[maybe_unused]] ssize_t n = ::write(wake_pipe[1], &b, 1);
            }
        }
    };

    struct ArmedFault
    {
        std::string replica;     /// empty => any replica
        std::string path_substr; /// empty => any write/multi path
        bool commit_first = true;
        size_t remaining = 0;
    };

    using BeforeRequestHook = std::function<void(const std::string & replica, const Coordination::ZooKeeperRequest & req)>;

    explicit SimKeeperServer(uint64_t seed, CoverageTracker & coverage_)
        : rng(seed ^ 0x9E3779B97F4A7C15ULL)
        , coverage(coverage_)
        , thread_pool(4, 48)
    {
        auto coord_settings = std::make_shared<DB::CoordinationSettings>();
        keeper_context = std::make_shared<DB::KeeperContext>(/*standalone_keeper=*/true, coord_settings);
        keeper_context->setDigestEnabled(false);
        storage = DB::KeeperStorage::create(/*tick_time_ms=*/500, /*superdigest_=*/"", keeper_context, /*initialize_system_nodes=*/true);
        reaper_thread = std::thread([this]() { runSessionReaper(); });
    }

    ~SimKeeperServer()
    {
        stop();
    }

    /// Bind a dedicated loopback listener port for `replica_name` (e.g. "r1", "r2", "r3", "admin").
    uint16_t addReplicaListener(const std::string & replica_name)
    {
        Poco::Net::ServerSocket sock(Poco::Net::SocketAddress("127.0.0.1", 0));
        const uint16_t port = sock.address().port();
        auto factory = Poco::SharedPtr<DB::TCPServerConnectionFactory>(new ConnFactory(*this, replica_name));
        Poco::Net::TCPServerParams::Ptr params = new Poco::Net::TCPServerParams();
        params->setMaxThreads(16);
        auto srv = std::make_unique<DB::TCPServer>(factory, thread_pool, sock, params);
        srv->start();
        listeners.push_back(std::move(srv));
        replica_ports[replica_name] = port;
        return port;
    }

    uint16_t getPort(const std::string & replica_name) const
    {
        return replica_ports.at(replica_name);
    }

    void stop()
    {
        if (stopped.exchange(true))
            return;
        reaper_cv.notify_all();
        if (reaper_thread.joinable())
            reaper_thread.join();
        {
            std::lock_guard lock(conn_mu);
            for (auto & [sid, conn] : active_sessions)
                conn->abortSocket();
            active_sessions.clear();
        }
        for (auto & srv : listeners)
        {
            if (srv)
                srv->stop();
        }
        listeners.clear();
    }

    /// Configure probabilistic Keeper faults (skipped for "admin").
    void configureProbabilisticFaults(
        double ambiguous_commit_prob_,
        double pre_commit_drop_prob_,
        const std::string & path_filter_ = "")
    {
        std::lock_guard lock(fault_mu);
        ambiguous_commit_prob = ambiguous_commit_prob_;
        pre_commit_drop_prob = pre_commit_drop_prob_;
        path_filter = path_filter_;
    }

    void clearFaults()
    {
        {
            std::lock_guard lock(fault_mu);
            ambiguous_commit_prob = 0.0;
            pre_commit_drop_prob = 0.0;
            path_filter.clear();
            armed_faults.clear();
            partitioned_replicas.clear();
            on_before_request_hook = nullptr;
        }
        expireOrphanedSessionsNow();
    }

    void setOnBeforeRequestHook(BeforeRequestHook hook)
    {
        std::lock_guard lock(fault_mu);
        on_before_request_hook = std::move(hook);
    }

    void armFault(const std::string & replica, const std::string & path_substr, bool commit_first, size_t count = 1)
    {
        std::lock_guard lock(fault_mu);
        armed_faults.push_back(ArmedFault{replica, path_substr, commit_first, count});
    }

    void setReplicaPartitioned(const std::string & replica, bool partitioned)
    {
        {
            std::lock_guard lock(fault_mu);
            if (partitioned)
                partitioned_replicas.insert(replica);
            else
                partitioned_replicas.erase(replica);
        }
        if (partitioned)
        {
            coverage.hit("keeper_partitions");
            abortReplicaConnections(replica, /*expire_in_storage=*/false);
        }
    }

    /// Force-expire all active Keeper sessions belonging to `replica`: deletes all ephemeral nodes
    /// (`/is_active`, `/block_numbers`, `/leader_election`, `/zero_copy/.../lock`) in `DB::KeeperStorage`,
    /// delivers watches to healthy peers, and aborts the replica's TCP socket!
    size_t expireReplicaSession(const std::string & replica)
    {
        const size_t n = abortReplicaConnections(replica, /*expire_in_storage=*/true);
        if (n > 0)
            coverage.hit("keeper_session_expirations", n);
        return n;
    }

    /// Direct in-process Oracle inspection helpers (bypassing network / fault injection).
    bool existsPath(const std::string & path)
    {
        auto req = std::make_shared<Coordination::ZooKeeperExistsRequest>();
        req->xid = 1;
        req->path = path;
        auto resp = executeLocalAdminRead(req);
        return resp && resp->error == Coordination::Error::ZOK;
    }

    std::optional<std::string> getPath(const std::string & path)
    {
        auto req = std::make_shared<Coordination::ZooKeeperGetRequest>();
        req->xid = 1;
        req->path = path;
        auto resp = executeLocalAdminRead(req);
        if (!resp || resp->error != Coordination::Error::ZOK)
            return std::nullopt;
        if (auto * g = dynamic_cast<Coordination::ZooKeeperGetResponse *>(resp.get()))
            return g->data;
        return std::nullopt;
    }

    std::vector<std::string> listPath(const std::string & path)
    {
        auto req = std::make_shared<Coordination::ZooKeeperSimpleListRequest>();
        req->xid = 1;
        req->path = path;
        auto resp = executeLocalAdminRead(req);
        if (!resp || resp->error != Coordination::Error::ZOK)
            return {};
        if (auto * l = dynamic_cast<Coordination::ZooKeeperListResponse *>(resp.get()))
            return l->names;
        return {};
    }

    /// Recursively wipe a ZooKeeper subtree (used to simulate catastrophic ZooKeeper metadata loss
    /// for `SYSTEM RESTORE REPLICA` testing).
    void removePathRecursive(const std::string & path)
    {
        if (!existsPath(path))
            return;
        for (const auto & child : listPath(path))
        {
            const std::string child_path = (path == "/") ? ("/" + child) : (path + "/" + child);
            removePathRecursive(child_path);
        }
        auto rm_req = std::make_shared<Coordination::ZooKeeperRemoveRequest>();
        rm_req->xid = 1;
        rm_req->path = path;
        rm_req->version = -1;
        executeRequest(/*session_id=*/0, rm_req, /*use_xid_64=*/false);
    }

private:
    enum class FaultDecision
    {
        None,
        PreCommitDrop,
        AmbiguousCommitDrop,
    };

    static bool isWriteOp(Coordination::OpNum op)
    {
        switch (op)
        {
            case Coordination::OpNum::Create:
            case Coordination::OpNum::Create2:
            case Coordination::OpNum::CreateIfNotExists:
            case Coordination::OpNum::Remove:
            case Coordination::OpNum::TryRemove:
            case Coordination::OpNum::RemoveRecursive:
            case Coordination::OpNum::Set:
            case Coordination::OpNum::SetACL:
            case Coordination::OpNum::Multi:
                return true;
            default:
                return false;
        }
    }

    static bool requestMatchesPath(const Coordination::ZooKeeperRequest & req, const std::string & needle)
    {
        if (needle.empty())
            return true;
        if (req.getPath().find(needle) != std::string::npos)
            return true;
        if (const auto * multi = dynamic_cast<const Coordination::ZooKeeperMultiRequest *>(&req))
        {
            for (const auto & sub : multi->requests)
            {
                if (sub && sub->getPath().find(needle) != std::string::npos)
                    return true;
            }
        }
        return false;
    }

    bool isReplicaPartitioned(const std::string & replica)
    {
        std::lock_guard lock(fault_mu);
        return partitioned_replicas.contains(replica);
    }

    FaultDecision decideFault(const std::string & replica, const Coordination::ZooKeeperRequest & req)
    {
        if (replica == "admin")
            return FaultDecision::None;
        if (!isWriteOp(req.getOpNum()))
            return FaultDecision::None;

        std::lock_guard lock(fault_mu);
        if (partitioned_replicas.contains(replica))
            return FaultDecision::PreCommitDrop;

        for (auto & af : armed_faults)
        {
            if (af.remaining == 0)
                continue;
            if (!af.replica.empty() && af.replica != replica)
                continue;
            if (!requestMatchesPath(req, af.path_substr))
                continue;
            --af.remaining;
            return af.commit_first ? FaultDecision::AmbiguousCommitDrop : FaultDecision::PreCommitDrop;
        }

        if (!path_filter.empty() && !requestMatchesPath(req, path_filter))
            return FaultDecision::None;

        if (ambiguous_commit_prob > 0.0 && rng.chance(ambiguous_commit_prob))
            return FaultDecision::AmbiguousCommitDrop;
        if (pre_commit_drop_prob > 0.0 && rng.chance(pre_commit_drop_prob))
            return FaultDecision::PreCommitDrop;
        return FaultDecision::None;
    }

    int64_t allocateSession(const std::shared_ptr<ConnectionState> & conn)
    {
        std::lock_guard lock(storage_mu);
        const int64_t sid = ++next_session_id;
        storage->getSessionID(10000);
        conn->session_id = sid;
        {
            std::lock_guard clock(conn_mu);
            active_sessions[sid] = conn;
        }
        return sid;
    }

    size_t abortReplicaConnections(const std::string & replica, bool expire_in_storage)
    {
        std::vector<std::shared_ptr<ConnectionState>> targets;
        {
            std::lock_guard lock(conn_mu);
            for (auto it = active_sessions.begin(); it != active_sessions.end(); )
            {
                if (it->second->replica_name == replica)
                {
                    targets.push_back(it->second);
                    it = active_sessions.erase(it);
                }
                else
                {
                    ++it;
                }
            }
        }
        for (auto & conn : targets)
        {
            if (conn->session_id > 0)
            {
                if (expire_in_storage)
                    closeSessionInStorage(conn->session_id);
                else
                    scheduleOrphanedSessionExpiry(conn->session_id, 300);
            }
            conn->abortSocket();
        }
        return targets.size();
    }

    void scheduleOrphanedSessionExpiry(int64_t session_id, int delay_ms)
    {
        {
            std::lock_guard lock(reaper_mu);
            orphaned_sessions.push_back({session_id, std::chrono::steady_clock::now() + std::chrono::milliseconds(delay_ms)});
        }
        reaper_cv.notify_one();
    }

    void expireOrphanedSessionsNow()
    {
        std::vector<int64_t> due;
        {
            std::lock_guard lock(reaper_mu);
            due.reserve(orphaned_sessions.size());
            for (const auto & item : orphaned_sessions)
                due.push_back(item.first);
            orphaned_sessions.clear();
        }
        for (int64_t sid : due)
            closeSessionInStorage(sid);
    }

    void runSessionReaper()
    {
        while (!stopped.load())
        {
            std::vector<int64_t> due;
            {
                std::unique_lock lock(reaper_mu);
                reaper_cv.wait_for(lock, std::chrono::milliseconds(50), [this]() { return stopped.load(); });
                if (stopped.load())
                    break;
                const auto now = std::chrono::steady_clock::now();
                for (auto it = orphaned_sessions.begin(); it != orphaned_sessions.end(); )
                {
                    if (it->second <= now)
                    {
                        due.push_back(it->first);
                        it = orphaned_sessions.erase(it);
                    }
                    else
                    {
                        ++it;
                    }
                }
            }
            for (int64_t sid : due)
                closeSessionInStorage(sid);
        }
    }

    void closeSessionInStorage(int64_t session_id)
    {
        DB::KeeperResponsesForSessions watch_resps;
        {
            std::lock_guard lock(storage_mu);
            auto close_req = std::make_shared<Coordination::ZooKeeperCloseRequest>();
            close_req->xid = Coordination::CLOSE_XID;
            const int64_t zxid = ++next_zxid;
            const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            DB::KeeperRequestForSession rfs;
            rfs.session_id = session_id;
            rfs.time = now_ms;
            rfs.request = close_req;
            DB::KeeperRequestBatch batch;
            batch.requests.push_back(rfs);
            batch.first_zxid = zxid;
            batch.log_idx = static_cast<uint64_t>(zxid);
            storage->preprocessBatch(batch, /*check_acl=*/false);
            watch_resps = storage->processOneRequest(close_req, session_id, zxid, /*produce_response=*/false);
            storage->endProcessBatch(batch);
        }
        deliverWatchResponses(watch_resps);
    }

    void deliverWatchResponses(const DB::KeeperResponsesForSessions & responses)
    {
        std::lock_guard lock(conn_mu);
        for (const auto & r : responses)
        {
            if (!r.response || r.response->xid != Coordination::WATCH_XID)
                continue;
            auto it = active_sessions.find(r.session_id);
            if (it != active_sessions.end())
                it->second->pushResponse(r.response);
        }
    }

    Coordination::ZooKeeperResponsePtr executeLocalAdminRead(const Coordination::ZooKeeperRequestPtr & req)
    {
        std::lock_guard lock(storage_mu);
        DB::KeeperRequestForSession rfs;
        rfs.session_id = 0;
        rfs.request = req;
        auto resps = storage->processLocalRequests({rfs}, /*check_acl=*/false);
        return resps.empty() ? nullptr : resps.front().response;
    }

    /// Execute one client request against `DB::KeeperStorage`, returning the client's response and dispatching watches.
    Coordination::ZooKeeperResponsePtr executeRequest(
        int64_t session_id,
        const Coordination::ZooKeeperRequestPtr & req,
        bool use_xid_64)
    {
        if (req->getOpNum() == Coordination::OpNum::Heartbeat)
        {
            auto resp = req->makeResponse();
            resp->xid = req->xid;
            resp->zxid = next_zxid;
            return resp;
        }
        if (req->getOpNum() == Coordination::OpNum::Sync)
        {
            auto resp = std::make_shared<Coordination::ZooKeeperSyncResponse>();
            resp->xid = req->xid;
            resp->zxid = next_zxid;
            resp->path = req->getPath();
            return resp;
        }

        const bool is_read = req->isReadRequest();
        DB::KeeperResponsesForSessions resps;
        {
            std::lock_guard lock(storage_mu);
            const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            if (is_read)
            {
                DB::KeeperRequestForSession rfs;
                rfs.session_id = session_id;
                rfs.time = now_ms;
                rfs.use_xid_64 = use_xid_64;
                rfs.request = req;
                resps = storage->processLocalRequests({rfs}, /*check_acl=*/false);
            }
            else
            {
                const int64_t zxid = ++next_zxid;
                DB::KeeperRequestForSession rfs;
                rfs.session_id = session_id;
                rfs.time = now_ms;
                rfs.use_xid_64 = use_xid_64;
                rfs.request = req;
                DB::KeeperRequestBatch batch;
                batch.requests.push_back(rfs);
                batch.first_zxid = zxid;
                batch.log_idx = static_cast<uint64_t>(zxid);
                storage->preprocessBatch(batch, /*check_acl=*/false);
                resps = storage->processOneRequest(req, session_id, zxid, /*produce_response=*/true);
                storage->endProcessBatch(batch);
            }
        }

        deliverWatchResponses(resps);
        for (const auto & r : resps)
        {
            if (r.session_id == session_id && r.response && r.response->xid != Coordination::WATCH_XID)
                return r.response;
        }
        auto fallback = req->makeResponse();
        fallback->xid = req->xid;
        return fallback;
    }

    class SimKeeperConnection final : public Poco::Net::TCPServerConnection
    {
    public:
        SimKeeperConnection(const Poco::Net::StreamSocket & sock_, SimKeeperServer & server_, std::string replica_)
            : Poco::Net::TCPServerConnection(sock_)
            , server(server_)
            , replica(std::move(replica_))
        {
        }

        void run() override
        {
            if (server.stopped.load() || server.isReplicaPartitioned(replica))
                return;

            socket().setNoDelay(true);
            socket().setReceiveTimeout(Poco::Timespan(5, 0));
            socket().setSendTimeout(Poco::Timespan(5, 0));

            auto conn = std::make_shared<ConnectionState>(replica, static_cast<int>(socket().impl()->sockfd()));

            DB::ReadBufferFromPocoSocket raw_in(socket());
            DB::WriteBufferFromPocoSocket raw_out(socket());
            std::optional<DB::CompressedReadBuffer> comp_in;
            std::optional<DB::CompressedWriteBuffer> comp_out;

            bool use_compression = false;
            bool use_xid_64 = false;
            bool expect_tracing = false;
            int64_t close_xid = Coordination::CLOSE_XID;
            int32_t timeout_ms = 10000;
            int64_t prev_session_id = 0;

            try
            {
                if (raw_in.eof())
                    return;

                int32_t handshake_len = 0;
                Coordination::read(handshake_len, raw_in);
                if (handshake_len <= 0 || handshake_len >= (1 << 24))
                    return;

                int32_t proto = 0;
                Coordination::read(proto, raw_in);
                if (proto == Coordination::ZOOKEEPER_PROTOCOL_VERSION_WITH_COMPRESSION)
                {
                    use_compression = true;
                }
                else if (proto >= Coordination::ZOOKEEPER_PROTOCOL_VERSION_WITH_TRACING)
                {
                    expect_tracing = true;
                    Coordination::read(use_xid_64, raw_in);
                    if (use_xid_64)
                        close_xid = Coordination::CLOSE_XID_64;
                    Coordination::read(use_compression, raw_in);
                }
                else if (proto >= Coordination::ZOOKEEPER_PROTOCOL_VERSION_WITH_XID_64)
                {
                    use_xid_64 = true;
                    close_xid = Coordination::CLOSE_XID_64;
                    Coordination::read(use_compression, raw_in);
                }

                int64_t last_zxid_seen = 0;
                Coordination::read(last_zxid_seen, raw_in);
                Coordination::read(timeout_ms, raw_in);
                if (timeout_ms <= 0)
                    timeout_ms = 10000;
                Coordination::read(prev_session_id, raw_in);
                std::array<char, Coordination::PASSWORD_LENGTH> passwd{};
                Coordination::read(passwd, raw_in);
                if (handshake_len == Coordination::CLIENT_HANDSHAKE_LENGTH_WITH_READONLY)
                {
                    int8_t ro = 0;
                    Coordination::read(ro, raw_in);
                }

                if (prev_session_id != 0)
                {
                    Coordination::write(Coordination::SERVER_HANDSHAKE_LENGTH, raw_out);
                    Coordination::write(proto, raw_out);
                    Coordination::write(int32_t{0}, raw_out);
                    Coordination::write(int64_t{0}, raw_out);
                    std::array<char, Coordination::PASSWORD_LENGTH> zpw{};
                    Coordination::write(zpw, raw_out);
                    raw_out.next();
                    return;
                }

                const int64_t sid = server.allocateSession(conn);

                Coordination::write(Coordination::SERVER_HANDSHAKE_LENGTH, raw_out);
                if (expect_tracing)
                    Coordination::write(Coordination::ZOOKEEPER_PROTOCOL_VERSION_WITH_TRACING, raw_out);
                else if (use_xid_64)
                    Coordination::write(Coordination::ZOOKEEPER_PROTOCOL_VERSION_WITH_XID_64, raw_out);
                else if (use_compression)
                    Coordination::write(Coordination::ZOOKEEPER_PROTOCOL_VERSION_WITH_COMPRESSION, raw_out);
                else
                    Coordination::write(Coordination::ZOOKEEPER_PROTOCOL_VERSION, raw_out);
                Coordination::write(timeout_ms, raw_out);
                Coordination::write(sid, raw_out);
                std::array<char, Coordination::PASSWORD_LENGTH> zpw{};
                Coordination::write(zpw, raw_out);
                raw_out.next();

                if (use_compression)
                {
                    comp_in.emplace(raw_in);
                    comp_out.emplace(raw_out, DB::CompressionCodecFactory::instance().get("LZ4", {}));
                }

                auto get_in = [&]() -> DB::ReadBuffer & { return comp_in ? static_cast<DB::ReadBuffer &>(*comp_in) : static_cast<DB::ReadBuffer &>(raw_in); };
                auto get_out = [&]() -> DB::WriteBuffer & { return comp_out ? static_cast<DB::WriteBuffer &>(*comp_out) : static_cast<DB::WriteBuffer &>(raw_out); };
                auto flush_out = [&]()
                {
                    if (comp_out)
                        comp_out->next();
                    raw_out.next();
                };

                bool clean_close = false;
                SCOPE_EXIT({
                    bool removed_here = false;
                    {
                        std::lock_guard lock(server.conn_mu);
                        auto it = server.active_sessions.find(sid);
                        if (it != server.active_sessions.end() && it->second == conn)
                        {
                            server.active_sessions.erase(it);
                            removed_here = true;
                        }
                    }
                    conn->closed.store(true, std::memory_order_release);
                    /// Clean up immediately on explicit Close; on abrupt TCP drop (ambiguous commit /
                    /// pre-commit drop), schedule realistic Keeper session expiry after 300ms so ephemeral
                    /// locks do not leak forever!
                    if (removed_here)
                    {
                        if (clean_close)
                            server.closeSessionInStorage(sid);
                        else
                            server.scheduleOrphanedSessionExpiry(sid, 300);
                    }
                    if (comp_out)
                        comp_out->cancel();
                    raw_out.cancel();
                });

                while (!server.stopped.load() && !conn->closed.load(std::memory_order_acquire))
                {
                    /// Drain any queued watch responses first.
                    auto flush_watches = [&]()
                    {
                        std::vector<Coordination::ZooKeeperResponsePtr> batch;
                        {
                            std::lock_guard lock(conn->resp_mu);
                            batch.swap(conn->pending_responses);
                        }
                        if (!batch.empty())
                        {
                            for (const auto & w : batch)
                                w->write(get_out(), use_xid_64);
                            flush_out();
                        }
                    };
                    flush_watches();

                    bool have_buffered_in = raw_in.hasPendingData() || (comp_in && comp_in->hasPendingData());
                    if (!have_buffered_in)
                    {
                        struct pollfd pfds[2];
                        pfds[0].fd = conn->sock_fd;
                        pfds[0].events = POLLIN;
                        pfds[0].revents = 0;
                        pfds[1].fd = conn->wake_pipe[0];
                        pfds[1].events = POLLIN;
                        pfds[1].revents = 0;

                        const int rc = ::poll(pfds, conn->wake_pipe[0] >= 0 ? 2 : 1, 200);
                        if (rc < 0)
                            break;
                        if (conn->closed.load(std::memory_order_acquire) || server.stopped.load())
                            break;
                        if (pfds[1].revents & POLLIN)
                        {
                            char drain_buf[64];
                            [[maybe_unused]] ssize_t dn = ::read(conn->wake_pipe[0], drain_buf, sizeof(drain_buf));
                            flush_watches();
                        }
                        if (!(pfds[0].revents & (POLLIN | POLLHUP | POLLERR)))
                            continue;
                    }

                    auto & in_buf = get_in();
                    if (in_buf.eof())
                        break;

                    int32_t length = 0;
                    Coordination::read(length, in_buf);
                    if (length < 0)
                        break;

                    int64_t xid = 0;
                    if (use_xid_64)
                    {
                        Coordination::read(xid, in_buf);
                    }
                    else
                    {
                        int32_t xid32 = 0;
                        Coordination::read(xid32, in_buf);
                        xid = xid32;
                    }

                    Coordination::OpNum opnum{};
                    Coordination::read(opnum, in_buf);
                    auto request = Coordination::ZooKeeperRequestFactory::instance().get(opnum);
                    request->xid = xid;
                    request->readImpl(in_buf);

                    if (expect_tracing)
                    {
                        uint8_t has_trace = 0;
                        Coordination::read(has_trace, in_buf);
                        if (has_trace)
                        {
                            DB::OpenTelemetry::TracingContext tc;
                            tc.deserialize(in_buf);
                        }
                    }

                    if (opnum == Coordination::OpNum::Close || xid == close_xid)
                    {
                        clean_close = true;
                        break;
                    }

                    const FaultDecision fault = server.decideFault(replica, *request);
                    if (fault == FaultDecision::PreCommitDrop)
                    {
                        server.coverage.hit("keeper_pre_commit_drops");
                        break;
                    }

                    BeforeRequestHook before_hook;
                    {
                        std::lock_guard lock(server.fault_mu);
                        before_hook = server.on_before_request_hook;
                    }
                    if (before_hook)
                        before_hook(replica, *request);

                    auto response = server.executeRequest(sid, request, use_xid_64);

                    if (fault == FaultDecision::AmbiguousCommitDrop)
                    {
                        /// Operation ALREADY COMMITTED in `DB::KeeperStorage`! Drop TCP socket without replying!
                        server.coverage.hit("keeper_ambiguous_commits");
                        break;
                    }

                    if (response)
                    {
                        response->write(get_out(), use_xid_64);
                        flush_out();
                    }
                }
            }
            catch (...)
            {
                /// Abrupt disconnect or injected socket shutdown.
            }
        }

    private:
        SimKeeperServer & server;
        std::string replica;
    };

    class ConnFactory final : public DB::TCPServerConnectionFactory
    {
    public:
        ConnFactory(SimKeeperServer & server_, std::string replica_)
            : server(server_)
            , replica(std::move(replica_))
        {
        }

        Poco::Net::TCPServerConnection * createConnectionImpl(const Poco::Net::StreamSocket & socket, DB::TCPServer &) override
        {
            return new SimKeeperConnection(socket, server, replica);
        }

    private:
        SimKeeperServer & server;
        std::string replica;
    };

    SimRandom rng;
    CoverageTracker & coverage;
    Poco::ThreadPool thread_pool;
    DB::KeeperContextPtr keeper_context;
    std::shared_ptr<DB::KeeperStorage> storage;
    std::mutex storage_mu;
    int64_t next_session_id = 0;
    int64_t next_zxid = 1;

    std::mutex conn_mu;
    std::unordered_map<int64_t, std::shared_ptr<ConnectionState>> active_sessions;

    std::mutex fault_mu;
    double ambiguous_commit_prob = 0.0;
    double pre_commit_drop_prob = 0.0;
    std::string path_filter;
    std::vector<ArmedFault> armed_faults;
    std::set<std::string> partitioned_replicas;
    BeforeRequestHook on_before_request_hook;

    std::vector<std::unique_ptr<DB::TCPServer>> listeners;
    std::map<std::string, uint16_t> replica_ports;
    std::atomic<bool> stopped{false};
    std::mutex reaper_mu;
    std::condition_variable reaper_cv;
    std::vector<std::pair<int64_t, std::chrono::steady_clock::time_point>> orphaned_sessions;
    std::thread reaper_thread;
};

}
