#include "AiServer.h"
#include "limit/ConcurrencyLimitHttpCodec.h"
#include "observability/AiServerCatRequest.h"
#include "observability/AiServerLogCategories.h"
#include "server/ConcurrencyLimitHttpHandler.h"
#include "server/HttpResponse.h"
#include "server/LlmRequestHandler.h"
#include "server/ModelListingHandler.h"
#include "server/TokenRateLimitHttpHandler.h"

#include <chrono>
#include <cstdint>
#include <string_view>
#include <utility>

#include <fiber/cat/CatClient.h>
#include "fiber/async/Sleep.h"
#include "fiber/async/WhenAny.h"
#include "fiber/common/Assert.h"
#include "fiber/http/HttpExchange.h"
#include "fiber/http/HttpExchangeIo.h"
#include "fiber/http/HttpHeaders.h"
#include "fiber/log/Log.h"

namespace fiber::ai_server {

namespace {

DEFINE_LOGGER(LOG_HTTP, kAiServerHttpLogger);

constexpr std::string_view kHealthPath = "/health";
constexpr std::string_view kHealthBody = "{\"status\":\"ok\"}\n";
constexpr std::string_view kReadyPath = "/ready";
constexpr std::string_view kOpenAiEmbeddingPath = "/v1/embeddings";
constexpr std::string_view kOpenAiResponsesPath = "/v1/responses";
constexpr std::string_view kOpenAiChatPath = "/v1/chat/completions";
constexpr std::string_view kAnthropicMessagesPath = "/v1/messages";
constexpr std::string_view kAnthropicMessageAliasPath = "/v1/message";
constexpr std::string_view kModelsPath = "/v1/models";
constexpr std::string_view kModelsPathPrefix = "/v1/models/";
constexpr std::string_view kMetricsPath = "/metrics";
constexpr std::string_view kMetricsAliasPath = "/_metric_prometheus";
constexpr std::string_view kRateLimitCheckPath = "/internal/llm/rate-limit/check";
constexpr std::string_view kRateLimitSettlePath = "/internal/llm/rate-limit/settle";
constexpr std::string_view kReadyBody = "{\"status\":\"ready\"}\n";
constexpr std::string_view kNotReadyBody = "{\"status\":\"not_ready\"}\n";
constexpr std::string_view kMethodNotAllowedBody = "{\"error\":\"method_not_allowed\"}\n";
constexpr std::string_view kNotFoundBody = "{\"error\":\"not_found\"}\n";
constexpr std::chrono::minutes kRateLimitSweepInterval{1};

std::int64_t wall_now_millis() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
            .count();
}

http::Http1ServerOptions make_server_options() noexcept {
    http::Http1ServerOptions options;
    options.drain_unread_body = true;
    return options;
}

async::Task<void> send_json(http::HttpExchange &exchange, const AiServerCatRequest &cat_request, int status_code,
                            std::string_view body, bool allow_get_and_head = false) {
    http::HttpHeaders headers(exchange.pool());
    headers.set_view("Content-Type", "application/json");
    if (allow_get_and_head) {
        headers.set_view("Allow", "GET, HEAD");
    }
    cat_request.inject_response_header(headers);

    auto sent = co_await send_fixed_response(exchange, headers, status_code,
                                             reinterpret_cast<const std::uint8_t *>(body.data()), body.size());
    if (!sent) {
        LOG(LOG_HTTP, DEBUG) << "response write failed path=" << fiber::log::quoted(exchange.uri().path)
                             << " status=" << status_code << " io_error=" << common::io_err_name(sent.error());
    }
}

} // namespace

AiServer::AiServer(event::EventLoop &accept_loop, event::EventLoopGroup &worker_group, dns::SharedDnsCache2 &dns_cache,
                   ProviderPoolOptions pool_options, cat::CatClient *cat_client, std::size_t audit_max_record_bytes,
                   log::AppenderId audit_appender_id, LlmAuditHttpSender *audit_http_sender,
                   SensitiveDetectorOptions sensitive_detector_options, bool propagate_provider_trace_headers) :
    accept_loop_(&accept_loop), worker_group_(&worker_group), cat_client_(cat_client),
    audit_max_record_bytes_(audit_max_record_bytes), audit_appender_id_(audit_appender_id),
    audit_http_sender_(audit_http_sender), workers_(worker_group.size()),
    http1_pool_(worker_group,
                http::Http1ConnectionPoolCore::Options{
                        .max_idle_per_group = pool_options.max_idle_per_group,
                        .max_idle_total = pool_options.max_idle_total,
                        .idle_timeout = pool_options.idle_timeout,
                        .initial_group_capacity = 16,
                }),
    rate_limiters_(worker_group.size()), rate_limit_remote_client_(http1_pool_),
    rate_limit_coordinator_(rate_limiters_, rate_limit_ring_, rate_limit_remote_client_),
    concurrency_limit_service_(worker_group), concurrency_limit_remote_client_(http1_pool_),
    concurrency_limit_coordinator_(concurrency_limit_service_, rate_limit_ring_, &concurrency_limit_remote_client_),
    provider_connections_(worker_group, dns_cache, http1_pool_),
    provider_client_(provider_connections_, propagate_provider_trace_headers),
    sensitive_detector_(worker_group, http1_pool_, std::move(sensitive_detector_options)), metrics_(worker_group),
    server_(accept_loop, [this](http::HttpExchange &exchange) { return handle(exchange); }, &worker_group) {
    FIBER_ASSERT(worker_group.size() > 0);
    config_stop_publisher_ = config_stop_.acquire_publisher();
    FIBER_ASSERT(config_stop_publisher_.has_value());
}

AiServer::~AiServer() {
    metrics_.stop_collecting();
    FIBER_ASSERT(config_tasks_.empty());
    FIBER_ASSERT(initial_installs_.empty());
    FIBER_ASSERT(sweep_tasks_.empty());
    FIBER_ASSERT(cat_detach_tasks_.empty());
}

async::Task<bool> AiServer::start_config_workers(LlmConfigManager &config_manager) noexcept {
    FIBER_ASSERT(accept_loop_->in_loop());
    FIBER_ASSERT(!config_workers_started_);
    if (!metrics_.valid() || !http1_pool_.init()) {
        co_return false;
    }
    http1_pool_initialized_ = true;
    if (!co_await provider_connections_.init()) {
        co_await http1_pool_.shutdown_async();
        http1_pool_initialized_ = false;
        co_return false;
    }
    if (!rate_limit_coordinator_.init()) {
        co_await provider_connections_.shutdown();
        co_await http1_pool_.shutdown_async();
        http1_pool_initialized_ = false;
        co_return false;
    }
    if (!concurrency_limit_remote_client_.init() || !concurrency_limit_service_.init() ||
        !concurrency_limit_coordinator_.init()) {
        co_await concurrency_limit_coordinator_.shutdown();
        co_await concurrency_limit_remote_client_.shutdown();
        co_await concurrency_limit_service_.shutdown();
        co_await rate_limit_coordinator_.shutdown();
        co_await provider_connections_.shutdown();
        co_await http1_pool_.shutdown_async();
        http1_pool_initialized_ = false;
        co_return false;
    }
    config_workers_started_ = true;
    sweep_tasks_.add();
    async::spawn([this]() { return sweep_rate_limits(); });

    const std::size_t worker_count = worker_group_->size();
    initial_installs_.add(worker_count);
    config_tasks_.add(worker_count);
    for (std::size_t i = 0; i < worker_count; ++i) {
        async::spawn(worker_group_->at(i), [this, i, subscription = config_manager.subscribe_snapshot()]() mutable {
            return watch_config(i, std::move(subscription));
        });
    }
    co_await initial_installs_.join();
    co_return !initial_install_failed_.load(std::memory_order_acquire);
}

async::DetachedTask AiServer::sweep_rate_limits() noexcept {
    FIBER_ASSERT(accept_loop_->in_loop());
    auto stop = config_stop_.subscribe();
    auto stop_snapshot = stop.current();
    while (!stop_snapshot.value || !*stop_snapshot.value) {
        auto result =
                co_await async::when_any([]() { return async::sleep(kRateLimitSweepInterval); },
                                         [&stop, version = stop_snapshot.version]() { return stop.next(version); });
        if (result.is<1>()) {
            std::move(result).get<1>();
            break;
        }
        std::move(result).get<0>();
        (void) rate_limiters_.sweep_expired(wall_now_millis());
        stop_snapshot = stop.current();
    }
    sweep_tasks_.done();
}

async::DetachedTask AiServer::detach_cat_worker() noexcept {
    if (cat_client_) {
        (void) co_await cat_client_->detach_current_event_loop();
    }
    cat_detach_tasks_.done();
}

async::Task<void> AiServer::detach_cat_workers() noexcept {
    if (!cat_client_ || cat_client_->state() != cat::CatClientState::Running) {
        co_return;
    }
    cat_detach_tasks_.add(worker_group_->size());
    for (std::size_t i = 0; i < worker_group_->size(); ++i) {
        async::spawn(worker_group_->at(i), [this]() { return detach_cat_worker(); });
    }
    co_await cat_detach_tasks_.join();
}

async::DetachedTask AiServer::watch_config(std::size_t worker_index,
                                           LlmConfigManager::SnapshotSubscriber subscription) noexcept {
    FIBER_ASSERT(worker_index < workers_.size());
    FIBER_ASSERT(&event::EventLoop::current() == &worker_group_->at(worker_index));

    WorkerState &worker = workers_[worker_index];
    auto stop = config_stop_.subscribe();
    auto stop_snapshot = stop.current();
    auto snapshot = subscription.current();
    for (;;) {
        if (stop_snapshot.value && *stop_snapshot.value) {
            break;
        }
        if (snapshot.value) {
            metrics_.set_config_generation(snapshot.value->generation);
            if (snapshot.value->project) {
                worker.provider_runtime.reconcile(*snapshot.value->project);
            }
            worker.config = snapshot.value;
            if (!worker.initial_installed) {
                worker.initial_installed = true;
                initial_installs_.done();
            }
        }
        auto result = co_await async::when_any(
                [&subscription, version = snapshot.version]() { return subscription.next(version); },
                [&stop, version = stop_snapshot.version]() { return stop.next(version); });
        if (result.is<1>()) {
            std::move(result).get<1>();
            break;
        }
        snapshot = std::move(result).get<0>();
        stop_snapshot = stop.current();
    }
    if (!worker.initial_installed) {
        initial_install_failed_.store(true, std::memory_order_release);
        initial_installs_.done();
    }
    worker.config.reset();
    config_tasks_.done();
}

common::IoResult<void> AiServer::bind(const net::SocketAddress &address, const net::ListenOptions &options) {
    FIBER_ASSERT(accept_loop_->in_loop());
    http::Http1Endpoint::Options endpoint_options;
    endpoint_options.address = address;
    endpoint_options.listen = options;
    endpoint_options.http1 = make_server_options();
    http1_endpoint_ = server_.add_endpoint<http::Http1Endpoint>(std::move(endpoint_options));
    if (http1_endpoint_ == nullptr) {
        return std::unexpected(common::IoErr::NoMem);
    }
    return server_.start();
}

async::DetachedTask AiServer::serve() { co_await server_.serve(); }

void AiServer::close() { server_.stop(); }

async::Task<void> AiServer::shutdown_and_wait() {
    FIBER_ASSERT(accept_loop_->in_loop());
    co_await server_.stop_and_wait();
    co_await detach_cat_workers();
    if (config_workers_started_ && !config_workers_stopping_) {
        config_workers_stopping_ = true;
        config_stop_publisher_->publish(true);
    }
    co_await config_tasks_.join();
    co_await sweep_tasks_.join();
    co_await rate_limit_coordinator_.shutdown();
    co_await concurrency_limit_coordinator_.shutdown();
    co_await concurrency_limit_remote_client_.shutdown();
    co_await concurrency_limit_service_.shutdown();
    co_await provider_connections_.shutdown();
    if (http1_pool_initialized_) {
        co_await http1_pool_.shutdown_async();
        http1_pool_initialized_ = false;
    }
    metrics_.stop_collecting();
    co_await metrics_.wait_for_idle();
}

int AiServer::fd() const noexcept { return http1_endpoint_ != nullptr ? http1_endpoint_->listener_fd() : -1; }

std::shared_ptr<const LlmConfigSnapshot> AiServer::current_config() const noexcept {
    const event::EventLoop &loop = event::EventLoop::current();
    FIBER_ASSERT(loop.group() == worker_group_);
    const std::size_t index = loop.group_index();
    FIBER_ASSERT(index < workers_.size());
    return workers_[index].config;
}

AiServer::WorkerState &AiServer::current_worker() noexcept {
    event::EventLoop &loop = event::EventLoop::current();
    FIBER_ASSERT(loop.group() == worker_group_);
    const std::size_t index = loop.group_index();
    FIBER_ASSERT(index < workers_.size());
    return workers_[index];
}

async::Task<void> AiServer::handle(http::HttpExchange &exchange) {
    AiServerCatRequest cat_request(exchange, cat_client_);
    const std::string_view path = exchange.uri().path;
    if (path == kRateLimitCheckPath || path == kRateLimitSettlePath) {
        TokenRateLimitHttpHandler handler(rate_limiters_, &cat_request);
        if (path == kRateLimitCheckPath) {
            co_await handler.handle_check(exchange);
        } else {
            co_await handler.handle_settle(exchange);
        }
        co_return;
    }
    if (path == kConcurrencyLimitRecordPath || path == kConcurrencyLimitSyncPath) {
        ConcurrencyLimitHttpHandler handler(concurrency_limit_service_, &cat_request);
        if (path == kConcurrencyLimitRecordPath) {
            co_await handler.handle_record(exchange);
        } else {
            co_await handler.handle_sync(exchange);
        }
        co_return;
    }
    if (path == kMetricsPath || path == kMetricsAliasPath) {
        if (!is_get_or_head(exchange.method())) {
            co_await send_json(exchange, cat_request, 405, kMethodNotAllowedBody, true);
            co_return;
        }
        const auto ring = rate_limit_ring_.snapshot();
        const SensitiveDetectorStats sensitive_stats = sensitive_detector_.stats();
#if AI_SERVER_AUDIT_HTTP
        const LlmAuditDeliveryStats delivery_stats =
                audit_http_sender_ ? audit_http_sender_->stats() : LlmAuditDeliveryStats{};
        auto collected = co_await metrics_.collect(rate_limiters_.stats(), ring ? ring->nodes.size() : 0, nullptr,
                                                   &delivery_stats, &sensitive_stats);
#else
        const log::AppenderStats audit_stats = log::LoggerManager::global().appender_stats(audit_appender_id_);
        auto collected = co_await metrics_.collect(rate_limiters_.stats(), ring ? ring->nodes.size() : 0, &audit_stats,
                                                   nullptr, &sensitive_stats);
#endif
        if (!collected) {
            co_await send_json(exchange, cat_request, collected.error() == common::IoErr::Busy ? 503 : 500,
                               collected.error() == common::IoErr::Busy
                                       ? std::string_view("{\"error\":\"metrics_busy\"}\n")
                                       : std::string_view("{\"error\":\"metrics_unavailable\"}\n"));
            co_return;
        }
        http::HttpHeaders headers(exchange.pool());
        headers.set_view("Content-Type", "text/plain; version=0.0.4; charset=utf-8");
        cat_request.inject_response_header(headers);
        (void) co_await send_fixed_response(exchange, headers, 200, std::move(*collected));
        co_return;
    }
    if (path == kOpenAiEmbeddingPath || path == kOpenAiResponsesPath || path == kOpenAiChatPath ||
        path == kAnthropicMessagesPath || path == kAnthropicMessageAliasPath) {
        WorkerState &worker = current_worker();
        const LlmWireProtocol protocol = path == kOpenAiEmbeddingPath   ? LlmWireProtocol::OpenAiEmbedding
                                         : path == kOpenAiResponsesPath ? LlmWireProtocol::OpenAiResponses
                                         : path == kOpenAiChatPath      ? LlmWireProtocol::OpenAiChatCompletions
                                                                        : LlmWireProtocol::AnthropicMessages;
        AiServerMetrics::Worker &metrics = metrics_.worker(event::EventLoop::current().group_index());
        metrics.request_started(protocol);
        const auto started = event::EventLoop::current().now();
        LlmRequestHandler handler(provider_client_, worker.provider_runtime, rate_limit_coordinator_, metrics,
                                  audit_max_record_bytes_,
#if AI_SERVER_AUDIT_HTTP
                                  audit_http_sender_,
#else
                                  nullptr,
#endif
                                  &concurrency_limit_coordinator_, &sensitive_detector_);
        co_await handler.handle(exchange, protocol, worker.config, &cat_request);
        metrics.request_finished(
                protocol, exchange.response_stats(),
                std::chrono::duration_cast<std::chrono::microseconds>(event::EventLoop::current().now() - started));
        co_return;
    }
    if (path == kModelsPath || path.starts_with(kModelsPathPrefix)) {
        WorkerState &worker = current_worker();
        ModelListingHandler handler;
        co_await handler.handle(exchange, worker.config, &cat_request,
                                path == kModelsPath ? std::string_view{} : path.substr(kModelsPathPrefix.size()));
        co_return;
    }
    if (path.starts_with("/v1/responses/") || path == "/v1/conversations" || path.starts_with("/v1/conversations/")) {
        co_await send_json(
                exchange, cat_request, 404,
                R"({"error":{"type":"invalid_request_error","code":"unsupported_endpoint","param":null,"message":"This endpoint is not supported by the stateless gateway."}})");
        co_return;
    }
    if (path != kHealthPath && path != kReadyPath) {
        co_await send_json(exchange, cat_request, 404, kNotFoundBody);
        co_return;
    }
    if (!is_get_or_head(exchange.method())) {
        co_await send_json(exchange, cat_request, 405, kMethodNotAllowedBody, true);
        co_return;
    }

    if (path == kHealthPath) {
        co_await send_json(exchange, cat_request, 200, kHealthBody);
        co_return;
    }
    const auto config = current_config();
    const auto ring = rate_limit_ring_.snapshot();
    if (config && ring && !ring->entries.empty()) {
        co_await send_json(exchange, cat_request, 200, kReadyBody);
        co_return;
    }
    co_await send_json(exchange, cat_request, 503, kNotReadyBody);
}

} // namespace fiber::ai_server
