#ifndef FIBER_AI_SERVER_AI_SERVER_H
#define FIBER_AI_SERVER_AI_SERVER_H

#include "config/LlmConfigManager.h"
#if AI_SERVER_AUDIT_HTTP
#include "audit/LlmAuditHttpSender.h"
#endif
#include "limit/ConcurrencyLimitCoordinator.h"
#include "limit/ConcurrencyLimitRemoteClient.h"
#include "limit/ConcurrencyLimitService.h"
#include "limit/RateLimitShardRing.h"
#include "limit/TokenRateLimitCoordinator.h"
#include "limit/TokenRateLimitRemoteClient.h"
#include "limit/TokenRateLimitService.h"
#include "observability/AiServerMetrics.h"
#include "provider/ProviderConnectionManager.h"
#include "provider/ProviderHttpClient.h"
#include "provider/ProviderRuntime.h"
#include "sensitive/SensitiveDetectorClient.h"

#include <atomic>
#include <cstddef>
#include <memory>
#include <optional>
#include <vector>

#include "fiber/async/Spawn.h"
#include "fiber/async/Task.h"
#include "fiber/async/WaitGroup.h"
#include "fiber/async/Watch.h"
#include "fiber/common/IoError.h"
#include "fiber/common/NonCopyable.h"
#include "fiber/common/NonMovable.h"
#include "fiber/dns/DnsCache2.h"
#include "fiber/event/EventLoop.h"
#include "fiber/event/EventLoopGroup.h"
#include "fiber/http/Server.h"
#include "fiber/http/StealableHttp1ConnectionPoolSet.h"
#include "fiber/http/endpoint/Http1Endpoint.h"
#include "fiber/log/LogConfig.h"
#include "fiber/net/SocketAddress.h"
#include "fiber/net/TcpListener.h"

namespace fiber::cat {
class CatClient;
}

namespace fiber::ai_server {

#if !AI_SERVER_AUDIT_HTTP
class LlmAuditHttpSender;
#endif

class AiServer final : public common::NonCopyable, public common::NonMovable {
public:
    AiServer(event::EventLoop &accept_loop, event::EventLoopGroup &worker_group, dns::SharedDnsCache2 &dns_cache,
             ProviderPoolOptions pool_options = {}, cat::CatClient *cat_client = nullptr,
             std::size_t audit_max_record_bytes = 0, log::AppenderId audit_appender_id = log::kInvalidAppenderId,
             LlmAuditHttpSender *audit_http_sender = nullptr, SensitiveDetectorOptions sensitive_detector_options = {},
             bool propagate_provider_trace_headers = false);
    ~AiServer();

    [[nodiscard]] async::Task<bool> start_config_workers(LlmConfigManager &config_manager) noexcept;
    [[nodiscard]] common::IoResult<void> bind(const net::SocketAddress &address, const net::ListenOptions &options);
    async::DetachedTask serve();
    void close();
    [[nodiscard]] async::Task<void> shutdown_and_wait();
    [[nodiscard]] int fd() const noexcept;
    [[nodiscard]] RateLimitShardRing &rate_limit_ring() noexcept { return rate_limit_ring_; }
    [[nodiscard]] ConcurrencyLimitService &concurrency_limit_service() noexcept { return concurrency_limit_service_; }
    [[nodiscard]] ConcurrencyLimitCoordinator &concurrency_limit_coordinator() noexcept {
        return concurrency_limit_coordinator_;
    }
    [[nodiscard]] SensitiveDetectorClient &sensitive_detector() noexcept { return sensitive_detector_; }

private:
    struct WorkerState {
        std::shared_ptr<const LlmConfigSnapshot> config;
        ProviderRuntimeRegistry provider_runtime;
        bool initial_installed = false;
    };

    [[nodiscard]] async::DetachedTask watch_config(std::size_t worker_index,
                                                   LlmConfigManager::SnapshotSubscriber subscription) noexcept;
    [[nodiscard]] async::DetachedTask sweep_rate_limits() noexcept;
    [[nodiscard]] async::DetachedTask detach_cat_worker() noexcept;
    [[nodiscard]] async::Task<void> detach_cat_workers() noexcept;
    [[nodiscard]] async::Task<void> handle(http::HttpExchange &exchange);
    [[nodiscard]] WorkerState &current_worker() noexcept;
    [[nodiscard]] std::shared_ptr<const LlmConfigSnapshot> current_config() const noexcept;

    event::EventLoop *accept_loop_ = nullptr;
    event::EventLoopGroup *worker_group_ = nullptr;
    cat::CatClient *cat_client_ = nullptr;
    std::size_t audit_max_record_bytes_ = 0;
    log::AppenderId audit_appender_id_ = log::kInvalidAppenderId;
    LlmAuditHttpSender *audit_http_sender_ = nullptr;
    std::vector<WorkerState> workers_;
    async::WaitGroup initial_installs_;
    async::WaitGroup config_tasks_;
    async::WaitGroup sweep_tasks_;
    async::WaitGroup cat_detach_tasks_;
    async::Watch<bool> config_stop_{false};
    std::optional<async::Watch<bool>::Publisher> config_stop_publisher_;
    std::atomic<bool> initial_install_failed_{false};
    bool config_workers_started_ = false;
    bool config_workers_stopping_ = false;
    bool http1_pool_initialized_ = false;
    http::StealableHttp1ConnectionPoolSet http1_pool_;
    TokenRateLimitService rate_limiters_;
    RateLimitShardRing rate_limit_ring_;
    TokenRateLimitRemoteClient rate_limit_remote_client_;
    TokenRateLimitCoordinator rate_limit_coordinator_;
    ConcurrencyLimitService concurrency_limit_service_;
    ConcurrencyLimitRemoteClient concurrency_limit_remote_client_;
    ConcurrencyLimitCoordinator concurrency_limit_coordinator_;
    ProviderConnectionManager provider_connections_;
    ProviderHttpClient provider_client_;
    SensitiveDetectorClient sensitive_detector_;
    AiServerMetrics metrics_;
    http::Server server_;
    http::Http1Endpoint *http1_endpoint_ = nullptr;
};

} // namespace fiber::ai_server

#endif // FIBER_AI_SERVER_AI_SERVER_H
