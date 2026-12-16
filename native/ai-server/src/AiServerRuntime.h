#ifndef FIBER_AI_SERVER_AI_SERVER_RUNTIME_H
#define FIBER_AI_SERVER_AI_SERVER_RUNTIME_H

#include "AiServer.h"
#include "AiServerConfig.h"
#include "config/LlmConfigManager.h"
#include "limit/RateLimitClusterMembership.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>

#include <fiber/async/Task.h>
#include <fiber/async/WaitGroup.h>
#include <fiber/async/Watch.h>
#include <fiber/cat/CatClient.h>
#include <fiber/common/IoError.h>
#include <fiber/common/NonCopyable.h>
#include <fiber/common/NonMovable.h>
#include <fiber/dns/DnsCache2.h>
#include <fiber/dns/DnsResolver.h>
#include <fiber/dns/DnsResolverLocal.h>
#include <fiber/event/EventLoop.h>
#include <fiber/event/EventLoopGroup.h>
#include <fiber/nacos/ConfigService.h>
#include <fiber/nacos/NacosClient.h>
#include <fiber/nacos/NacosCreateError.h>
#include <fiber/nacos/NamingService.h>
#include <fiber/net/TcpListener.h>

namespace fiber::ai_server {

enum class AiServerRuntimeErrorCode : std::uint8_t {
    CreateDnsResolver,
    CreateNacosClient,
    CreateConfigService,
    CreateNamingService,
    CreateCatClient,
    AllocateRuntime,
    Bind,
    StartNacosClient,
    StartConfigService,
    StartNamingService,
    StartCatClient,
    StartConfigManager,
    StartRateLimitCluster,
    InitialConfigRejected,
    InitialConfigUnavailable,
    InitialConfigTimeout,
};

struct AiServerRuntimeError {
    AiServerRuntimeErrorCode code = AiServerRuntimeErrorCode::AllocateRuntime;
    common::IoErr io_error = common::IoErr::None;
    nacos::NacosCreateErrorCode create_error = nacos::NacosCreateErrorCode::InvalidState;
    nacos::ConfigServiceErrorCode config_error = nacos::ConfigServiceErrorCode::Protocol;
    nacos::NamingServiceErrorCode naming_error = nacos::NamingServiceErrorCode::Protocol;
    std::string message;
    std::shared_ptr<const LlmConfigFailure> llm_config_failure;
};

enum class AiServerRuntimeState : std::uint8_t {
    Created,
    Starting,
    Running,
    Stopping,
    Stopped,
};

class AiServerRuntime final : public common::NonCopyable, public common::NonMovable {
public:
    [[nodiscard]] static std::expected<std::unique_ptr<AiServerRuntime>, AiServerRuntimeError>
    create(event::EventLoop &accept_loop, event::EventLoop &nacos_loop, event::EventLoop &cat_loop,
           event::EventLoopGroup &http_workers, const AiServerConfig &config, std::size_t audit_max_record_bytes,
           log::AppenderId audit_appender_id, const net::ListenOptions &listen_options = {});

    ~AiServerRuntime();

    [[nodiscard]] async::Task<std::expected<void, AiServerRuntimeError>> start() noexcept;
    [[nodiscard]] async::Task<void> shutdown() noexcept;

    [[nodiscard]] AiServerRuntimeState state() const noexcept { return state_; }
    [[nodiscard]] int fd() const noexcept { return server_.fd(); }

private:
    struct NacosStartStatus {
        bool success = false;
        AiServerRuntimeError error;
    };

    struct ClusterStartStatus {
        bool success = false;
        AiServerRuntimeError error;
    };

    struct CatStartStatus {
        bool success = false;
        AiServerRuntimeError error;
    };

    // One process-wide DNS cache shared by every resolver stack (worker provider
    // resolution, Nacos server resolution), plus the per-nacos-loop resolver stack.
    // Objects are heap-owned because they are non-movable; created in create() before
    // the event loops start (init is state-setting, no loop affinity).
    struct RuntimeDns {
        std::unique_ptr<dns::SharedDnsCache2> cache;
        event::EventLoop *cache_loop = nullptr;
        std::unique_ptr<dns::DnsResolverLocal> nacos_local;
        std::unique_ptr<dns::DnsResolver> nacos_resolver;
        std::unique_ptr<dns::AddressResolver> nacos_address_resolver;
    };

    AiServerRuntime(event::EventLoop &accept_loop, event::EventLoop &nacos_loop, event::EventLoop &cat_loop,
                    event::EventLoopGroup &http_workers, net::SocketAddress listen_address,
                    net::ListenOptions listen_options, std::chrono::milliseconds initial_config_timeout,
                    net::IpAddress advertise_address, ProviderPoolOptions provider_pool,
                    bool propagate_provider_trace_headers, std::string service_name, std::string service_group,
                    std::string nacos_cluster, RuntimeDns dns, std::unique_ptr<cat::CatClient> cat_client,
#if AI_SERVER_AUDIT_HTTP
                    std::unique_ptr<LlmAuditHttpSender> audit_sender,
#endif
                    std::size_t audit_max_record_bytes, log::AppenderId audit_appender_id,
                    std::unique_ptr<nacos::NacosClient> nacos_client,
                    std::unique_ptr<nacos::ConfigService> config_service,
                    std::unique_ptr<nacos::NamingService> naming_service,
                    SensitiveDetectorOptions sensitive_detector_options, std::string sensitive_app_service,
                    std::string sensitive_app_group) noexcept;

    [[nodiscard]] async::DetachedTask start_nacos() noexcept;
    [[nodiscard]] async::DetachedTask start_cat() noexcept;
    [[nodiscard]] async::DetachedTask start_rate_limit_cluster(std::string advertise_ipv4, std::uint16_t port) noexcept;
    [[nodiscard]] async::DetachedTask shutdown_nacos() noexcept;
    [[nodiscard]] async::DetachedTask shutdown_cat() noexcept;
    [[nodiscard]] async::Task<void> stop_nacos() noexcept;
    [[nodiscard]] async::Task<void> stop_cat() noexcept;
    [[nodiscard]] async::Task<void> stop_dns() noexcept;
    [[nodiscard]] async::Task<void> fail_start() noexcept;
    static void on_console_api_update(void *context,
                                      const nacos::SubscriptionResult<nacos::ServiceInfo> &result) noexcept;
    static void on_sensitive_app_update(void *context,
                                        const nacos::SubscriptionResult<nacos::ServiceInfo> &result) noexcept;
    static void leak_dns(RuntimeDns &dns) noexcept;

    event::EventLoop *accept_loop_ = nullptr;
    event::EventLoop *nacos_loop_ = nullptr;
    event::EventLoop *cat_loop_ = nullptr;
    net::SocketAddress listen_address_;
    net::ListenOptions listen_options_;
    std::chrono::milliseconds initial_config_timeout_{0};
    net::IpAddress advertise_address_;
    std::unique_ptr<cat::CatClient> cat_client_;
    std::unique_ptr<nacos::NacosClient> nacos_client_;
    std::unique_ptr<nacos::ConfigService> config_service_;
    std::unique_ptr<nacos::NamingService> naming_service_;
#if AI_SERVER_AUDIT_HTTP
    std::unique_ptr<LlmAuditHttpSender> audit_sender_;
#endif
    nacos::Subscription<nacos::ServiceInfo> console_api_subscription_;
    nacos::Subscription<nacos::ServiceInfo> sensitive_app_subscription_;
    std::string sensitive_app_service_;
    std::string sensitive_app_group_;
    LlmConfigManager config_manager_;
    RuntimeDns dns_;
    AiServer server_;
    RateLimitClusterMembership rate_limit_membership_;
    async::WaitGroup nacos_start_tasks_;
    async::Watch<NacosStartStatus> nacos_start_status_;
    std::optional<async::Watch<NacosStartStatus>::Publisher> nacos_start_publisher_;
    async::WaitGroup cat_start_tasks_;
    async::Watch<CatStartStatus> cat_start_status_;
    std::optional<async::Watch<CatStartStatus>::Publisher> cat_start_publisher_;
    async::WaitGroup cluster_start_tasks_;
    async::Watch<ClusterStartStatus> cluster_start_status_;
    std::optional<async::Watch<ClusterStartStatus>::Publisher> cluster_start_publisher_;
    async::Watch<bool> nacos_stopped_{false};
    std::optional<async::Watch<bool>::Publisher> nacos_stopped_publisher_;
    async::Watch<bool> cat_stopped_{false};
    std::optional<async::Watch<bool>::Publisher> cat_stopped_publisher_;
    AiServerRuntimeState state_ = AiServerRuntimeState::Created;
    bool nacos_shutdown_spawned_ = false;
    bool cat_shutdown_spawned_ = false;
};

} // namespace fiber::ai_server

#endif // FIBER_AI_SERVER_AI_SERVER_RUNTIME_H
