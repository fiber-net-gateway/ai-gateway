#ifndef FIBER_AI_SERVER_METRICS_H
#define FIBER_AI_SERVER_METRICS_H

#include "../config/LlmConfigSnapshot.h"
#include "../limit/TokenRateLimiter.h"
#include "../protocol/PromptAffinity.h"
#include "../protocol/ResponsesObservation.h"
#include "../protocol/TokenUsage.h"
#include "../provider/ProviderHttpClient.h"
#include "../sensitive/SensitiveDetector.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

#include <fiber/async/Task.h>
#include <fiber/common/IoError.h>
#include <fiber/common/NonCopyable.h>
#include <fiber/common/NonMovable.h>
#include <fiber/common/mem/IoBufChain.h>
#include <fiber/event/EventLoopGroup.h>
#include <fiber/http/HttpExchange.h>
#include <fiber/log/Appender.h>
#include <fiber/prometheus/Counter.h>
#include <fiber/prometheus/DynamicCounter.h>
#include <fiber/prometheus/Gauge.h>
#include <fiber/prometheus/Histogram.h>
#include <fiber/prometheus/MetricsRegistry.h>

namespace fiber::ai_server {

struct LlmAuditDeliveryStats;

constexpr std::size_t sensitive_outcome_count() noexcept {
    return static_cast<std::size_t>(SensitiveDetectOutcome::Count);
}

enum class RateLimitCheckMetric : std::uint8_t {
    Bypass,
    Allowed,
    Denied,
    Error,
    Count,
};

enum class RateLimitSettleMetric : std::uint8_t {
    Usage,
    NoUsage,
    Error,
    Count,
};

enum class SseDrainMetric : std::uint8_t {
    Completed,
    UpstreamError,
    Timeout,
    Count,
};

class AiServerMetrics final : public common::NonCopyable, public common::NonMovable {
public:
    class Worker {
    public:
        void request_started(LlmWireProtocol protocol) noexcept;
        void request_finished(LlmWireProtocol protocol, const http::HttpResponseStats &response,
                              std::chrono::microseconds duration) noexcept;
        void provider_attempt(LlmWireProtocol protocol) noexcept;
        void provider_failure(LlmWireProtocol protocol) noexcept;
        void provider_retry(LlmWireProtocol protocol) noexcept;
        void provider_transport_failure(LlmWireProtocol protocol, ProviderHttpErrorCode phase) noexcept;
        void provider_attempts_skipped(LlmWireProtocol protocol, std::size_t count) noexcept;
        void dns_backoff_hit(LlmWireProtocol protocol) noexcept;
        void provider_circuit_open(LlmWireProtocol protocol) noexcept;
        void route_key(LlmWireProtocol protocol, PromptRouteKeySource source) noexcept;
        void rate_limit_check(RateLimitCheckMetric result) noexcept;
        void rate_limit_settle(RateLimitSettleMetric result) noexcept;
        void sse_failure(LlmWireProtocol protocol) noexcept;
        void sse_drain(LlmWireProtocol protocol, SseDrainMetric result) noexcept;
        void embedding_usage(bool known) noexcept { embedding_usage_[known ? 0 : 1].inc(); }
        void responses_result(ResponsesResult result) noexcept {
            responses_results_[static_cast<std::size_t>(result)].inc();
        }
        void responses_policy(const ResponsesBodyPolicyInfo &policy) noexcept {
            if (policy.store_was_true)
                responses_rewrites_[0].inc();
            if (policy.background_was_true)
                responses_rewrites_[1].inc();
            if (policy.previous_response_removed)
                responses_rewrites_[2].inc();
            if (policy.conversation_removed)
                responses_rewrites_[3].inc();
        }
        void audit_generated() noexcept;
        void audit_generation_failed() noexcept;
        void audit_capture_incomplete() noexcept;
        // Sensitive filter outcomes are only counted for models configured
        // dry_run/block; disable never touches these counters (design doc
        // section 9).
        void sensitive_filter(LlmWireProtocol protocol, SensitiveFilterMode mode,
                              SensitiveDetectOutcome outcome) noexcept;
        // Per-model split of the same outcomes over a capacity-bounded dynamic
        // series family (ai_server_sensitive_filter_model_total{model,mode,
        // outcome}); the aggregate above stays exact when this drops.
        void sensitive_filter_model(std::string_view model, SensitiveFilterMode mode,
                                    SensitiveDetectOutcome outcome) noexcept;
        void sensitive_filter_latency(LlmWireProtocol protocol, std::chrono::microseconds duration) noexcept;
        // Token usage lands on the exact totals, then on two capacity-bounded
        // dynamic series families: ai_server_user_token_usage_total{username,
        // model,token_type} and ai_server_provider_token_usage_total{provider_
        // name,protocol,token_type}; `model` is the logical model name the
        // request was authorized for.
        void token_usage(std::string_view username, std::string_view model_name, std::string_view provider_name,
                         LlmWireProtocol protocol, const LlmTokenUsage &usage) noexcept;

    private:
        friend class AiServerMetrics;

        static constexpr std::size_t kProtocolCount = static_cast<std::size_t>(LlmWireProtocol::Count);
        static constexpr std::size_t kRequestResultCount = 4;
        static constexpr std::size_t kRouteKeySourceCount = static_cast<std::size_t>(PromptRouteKeySource::Count);

        std::array<std::array<prometheus::CounterRef, kRequestResultCount>, kProtocolCount> requests_;
        std::array<prometheus::HistogramRef, kProtocolCount> request_duration_;
        std::array<prometheus::GaugeRef, kProtocolCount> inflight_;
        std::array<prometheus::CounterRef, kProtocolCount> provider_attempts_;
        std::array<prometheus::CounterRef, kProtocolCount> provider_failures_;
        std::array<prometheus::CounterRef, kProtocolCount> provider_retries_;
        std::array<std::array<prometheus::CounterRef, static_cast<std::size_t>(ProviderHttpErrorCode::Count)>,
                   kProtocolCount>
                provider_transport_failures_;
        std::array<prometheus::CounterRef, kProtocolCount> provider_attempts_skipped_;
        std::array<prometheus::CounterRef, kProtocolCount> dns_backoff_hits_;
        std::array<prometheus::CounterRef, kProtocolCount> provider_circuit_opens_;
        std::array<std::array<prometheus::CounterRef, kRouteKeySourceCount>, kProtocolCount> route_keys_;
        std::array<prometheus::CounterRef, static_cast<std::size_t>(RateLimitCheckMetric::Count)> rate_limit_checks_;
        std::array<prometheus::CounterRef, static_cast<std::size_t>(RateLimitSettleMetric::Count)> rate_limit_settles_;
        std::array<prometheus::CounterRef, kProtocolCount> sse_failures_;
        std::array<std::array<prometheus::CounterRef, static_cast<std::size_t>(SseDrainMetric::Count)>, kProtocolCount>
                sse_drains_;
        std::array<prometheus::CounterRef, static_cast<std::size_t>(ResponsesResult::Count)> responses_results_;
        std::array<prometheus::CounterRef, 4> responses_rewrites_;
        std::array<prometheus::CounterRef, 2> embedding_usage_;
        prometheus::CounterRef audit_generated_;
        prometheus::CounterRef audit_generation_failures_;
        prometheus::CounterRef audit_capture_incomplete_;
        std::array<prometheus::CounterRef, 3> token_totals_;
        std::array<prometheus::CounterRef, 2> token_usage_failures_;
        std::array<prometheus::CounterRef, kProtocolCount * 2 * sensitive_outcome_count()> sensitive_filters_;
        std::array<prometheus::HistogramRef, kProtocolCount> sensitive_latency_;
        AiServerMetrics *owner_ = nullptr;
    };

    explicit AiServerMetrics(event::EventLoopGroup &workers);
    ~AiServerMetrics();

    [[nodiscard]] bool valid() const noexcept { return valid_; }
    [[nodiscard]] Worker &worker(std::size_t index) noexcept;

    void set_config_generation(std::uint64_t generation) noexcept;
    [[nodiscard]] async::Task<common::IoResult<mem::IoBufChain>>
    collect(TokenRateLimiterStats limiter_stats, std::size_t cluster_nodes,
            const log::AppenderStats *audit_stats = nullptr,
            const LlmAuditDeliveryStats *audit_delivery_stats = nullptr,
            const SensitiveDetectorStats *sensitive_stats = nullptr) noexcept;

    void stop_collecting() noexcept;
    [[nodiscard]] async::Task<void> wait_for_idle() noexcept;

private:
    [[nodiscard]] bool initialize(event::EventLoopGroup &workers);

    prometheus::MetricsRegistry registry_;
    std::optional<prometheus::DynamicCounter> user_token_usage_;
    std::optional<prometheus::DynamicCounter> provider_token_usage_;
    std::optional<prometheus::DynamicCounter> sensitive_filter_models_;
    std::vector<Worker> workers_;
    std::atomic<std::uint64_t> config_generation_{0};
    bool collecting_stopped_ = false;
    bool valid_ = false;
};

} // namespace fiber::ai_server

#endif // FIBER_AI_SERVER_METRICS_H
