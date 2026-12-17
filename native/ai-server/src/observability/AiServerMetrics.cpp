#include "AiServerMetrics.h"

#include "../audit/LlmAuditHttpSender.h"
#include "ProcessMetrics.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <limits>
#include <optional>
#include <string_view>
#include <utility>

#include <fiber/common/Assert.h>
#include <fiber/common/mem/IoBuf.h>

namespace fiber::ai_server {
namespace {

constexpr std::size_t kMaxMetricsOutputBytes = 16 * 1024 * 1024;
constexpr std::array<std::string_view, static_cast<std::size_t>(LlmWireProtocol::Count)> kProtocolNames{
        "openai", "anthropic", "openai-responses", "openai-embedding"};
constexpr std::array<std::string_view, 3> kTokenTypes{"in_cache", "in_nocache", "out"};
constexpr std::array<std::string_view, static_cast<std::size_t>(PromptRouteKeySource::Count)> kRouteKeySources{
        "openai_prompt_cache_key",         "openai_semantic_anchor",           "anthropic_metadata_user_id",
        "anthropic_explicit_cache_anchor", "anthropic_automatic_cache_anchor", "anthropic_conversation_anchor",
        "principal_model_fallback",        "responses_semantic_anchor",
};
constexpr std::array<std::string_view, static_cast<std::size_t>(ProviderHttpErrorCode::Count)> kFailurePhases{
        "invalid_endpoint", "no_service_endpoint", "dns",       "pool_shutdown",      "connect",          "send_header",
        "send_body",        "read_header",         "read_body", "response_too_large", "invalid_response",
};
constexpr std::string_view kUserTokenUsageMetric = "ai_server_user_token_usage_total";
constexpr std::string_view kProviderTokenUsageMetric = "ai_server_provider_token_usage_total";
constexpr std::string_view kUserTokenUsageFamily = "user_token_usage";
constexpr std::string_view kProviderTokenUsageFamily = "provider_token_usage";
constexpr std::size_t kMaxUserTokenUsageSeries = 16384;
constexpr std::size_t kMaxProviderTokenUsageSeries = 2048;
constexpr std::string_view kSensitiveFilterModelMetric = "ai_server_sensitive_filter_model_total";
constexpr std::string_view kSensitiveFilterModelFamily = "sensitive_filter_model";
constexpr std::size_t kMaxSensitiveFilterModelSeries = 1024;
constexpr std::array<std::string_view, 2> kSensitiveModeNames{"dry_run", "block"};
constexpr std::array<std::string_view, sensitive_outcome_count()> kSensitiveOutcomeNames{"allowed", "blocked", "error",
                                                                                         "no_endpoint", "oversize"};
constexpr std::size_t kMetricsChunkBytes = 4 * 1024;
constexpr std::uint64_t kNanosecondsPerSecond = 1'000'000'000;

constexpr std::size_t protocol_index(LlmWireProtocol protocol) noexcept { return llm_protocol_index(protocol); }

std::size_t request_result_index(const http::HttpResponseStats &response) noexcept {
    if (response.terminal_error != common::IoErr::None || !response.completed) {
        return 3;
    }
    if (response.status_code >= 200 && response.status_code < 400) {
        return 0;
    }
    if (response.status_code >= 400 && response.status_code < 500) {
        return 1;
    }
    return 2;
}

class BoundedTextBuilder {
public:
    BoundedTextBuilder(mem::IoBufChain &output, std::size_t max_size) noexcept :
        output_(&output), max_size_(max_size), written_(output.readable_bytes()) {}

    [[nodiscard]] bool append(std::string_view value) noexcept {
        if (error_ != common::IoErr::None) {
            return false;
        }
        if (written_ > max_size_ || value.size() > max_size_ - written_) {
            error_ = common::IoErr::MessageTooLarge;
            return false;
        }
        while (!value.empty()) {
            mem::IoBuf *tail = output_->back();
            if (!tail || tail->writable() == 0) {
                const std::size_t capacity = std::min(kMetricsChunkBytes, max_size_ - written_);
                mem::IoBuf chunk = mem::IoBuf::allocate(capacity);
                if (!chunk || !output_->append(std::move(chunk))) {
                    error_ = common::IoErr::NoMem;
                    return false;
                }
                tail = output_->back();
            }
            const std::size_t count = std::min(value.size(), tail->writable());
            std::memcpy(tail->writable_data(), value.data(), count);
            output_->commit_back(count);
            written_ += count;
            value.remove_prefix(count);
        }
        return true;
    }

    [[nodiscard]] bool append_uint(std::uint64_t value) noexcept {
        std::array<char, std::numeric_limits<std::uint64_t>::digits10 + 2> buffer{};
        const auto converted = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
        if (converted.ec != std::errc{}) {
            error_ = common::IoErr::Invalid;
            return false;
        }
        return append(std::string_view(buffer.data(), static_cast<std::size_t>(converted.ptr - buffer.data())));
    }

    [[nodiscard]] bool append_seconds(std::uint64_t nanoseconds) noexcept {
        if (!append_uint(nanoseconds / kNanosecondsPerSecond)) {
            return false;
        }
        const std::uint64_t remainder = nanoseconds % kNanosecondsPerSecond;
        if (remainder == 0) {
            return true;
        }

        std::array<char, 9> fraction{};
        std::uint64_t value = remainder;
        for (std::size_t index = fraction.size(); index > 0; --index) {
            fraction[index - 1] = static_cast<char>('0' + value % 10);
            value /= 10;
        }
        std::size_t length = fraction.size();
        while (length > 0 && fraction[length - 1] == '0') {
            --length;
        }
        return append(".") && append(std::string_view(fraction.data(), length));
    }

    [[nodiscard]] bool append_label_value(std::string_view value) noexcept {
        std::size_t start = 0;
        for (std::size_t index = 0; index < value.size(); ++index) {
            const char ch = value[index];
            if (ch != '\\' && ch != '"' && ch != '\n') {
                continue;
            }
            if (!append(value.substr(start, index - start)) ||
                !append(ch == '\\' ? std::string_view("\\\\")
                                   : (ch == '"' ? std::string_view("\\\"") : std::string_view("\\n")))) {
                return false;
            }
            start = index + 1;
        }
        return append(value.substr(start));
    }

    [[nodiscard]] common::IoErr error() const noexcept { return error_; }

private:
    mem::IoBufChain *output_ = nullptr;
    std::size_t max_size_ = 0;
    std::size_t written_ = 0;
    common::IoErr error_ = common::IoErr::None;
};

[[nodiscard]] bool append_gauge(BoundedTextBuilder &output, std::string_view name, std::string_view help,
                                std::uint64_t value) noexcept {
    return output.append("# HELP ") && output.append(name) && output.append(" ") && output.append(help) &&
           output.append("\n# TYPE ") && output.append(name) && output.append(" gauge\n") && output.append(name) &&
           output.append(" ") && output.append_uint(value) && output.append("\n");
}

[[nodiscard]] bool append_counter(BoundedTextBuilder &output, std::string_view name, std::string_view help,
                                  std::uint64_t value) noexcept {
    return output.append("# HELP ") && output.append(name) && output.append(" ") && output.append(help) &&
           output.append("\n# TYPE ") && output.append(name) && output.append(" counter\n") && output.append(name) &&
           output.append(" ") && output.append_uint(value) && output.append("\n");
}

[[nodiscard]] bool append_route_key_info(BoundedTextBuilder &output) noexcept {
    return output.append("# HELP ai_server_route_key_info Active Provider route key algorithm.\n"
                         "# TYPE ai_server_route_key_info gauge\n"
                         "ai_server_route_key_info{algorithm=\"cache-affinity-v1\"} 1\n");
}

[[nodiscard]] bool append_seconds_metric(BoundedTextBuilder &output, std::string_view name, std::string_view help,
                                         std::string_view type, std::uint64_t nanoseconds) noexcept {
    return output.append("# HELP ") && output.append(name) && output.append(" ") && output.append(help) &&
           output.append("\n# TYPE ") && output.append(name) && output.append(" ") && output.append(type) &&
           output.append("\n") && output.append(name) && output.append(" ") && output.append_seconds(nanoseconds) &&
           output.append("\n");
}

[[nodiscard]] bool append_process_metrics(BoundedTextBuilder &output) noexcept {
    const ProcessMetricsSnapshot metrics = collect_process_metrics();
    if (metrics.cpu_time_nanoseconds &&
        !append_seconds_metric(output, "process_cpu_seconds_total", "Total user and system CPU time spent in seconds.",
                               "counter", *metrics.cpu_time_nanoseconds)) {
        return false;
    }
    if (metrics.resident_memory_bytes &&
        !append_gauge(output, "process_resident_memory_bytes", "Resident memory size in bytes.",
                      *metrics.resident_memory_bytes)) {
        return false;
    }
    if (metrics.virtual_memory_bytes && !append_gauge(output, "process_virtual_memory_bytes",
                                                      "Virtual memory size in bytes.", *metrics.virtual_memory_bytes)) {
        return false;
    }
    if (metrics.start_time_nanoseconds &&
        !append_seconds_metric(output, "process_start_time_seconds",
                               "Start time of the process since unix epoch in seconds.", "gauge",
                               *metrics.start_time_nanoseconds)) {
        return false;
    }
    if (metrics.open_fds &&
        !append_gauge(output, "process_open_fds", "Number of open file descriptors.", *metrics.open_fds)) {
        return false;
    }
    if (metrics.max_fds &&
        !append_gauge(output, "process_max_fds", "Maximum number of open file descriptors.", *metrics.max_fds)) {
        return false;
    }
    return true;
}

template<std::size_t N>
[[nodiscard]] bool append_labeled_metric(BoundedTextBuilder &output, std::string_view name, std::string_view help,
                                         std::string_view type, const std::array<std::string_view, N> &families,
                                         const std::array<std::uint64_t, N> &values) noexcept {
    if (!output.append("# HELP ") || !output.append(name) || !output.append(" ") || !output.append(help) ||
        !output.append("\n# TYPE ") || !output.append(name) || !output.append(" ") || !output.append(type) ||
        !output.append("\n")) {
        return false;
    }
    for (std::size_t i = 0; i < families.size(); ++i) {
        if (!output.append(name) || !output.append("{family=\"") || !output.append_label_value(families[i]) ||
            !output.append("\"} ") || !output.append_uint(values[i]) || !output.append("\n")) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool
append_dynamic_series_diagnostics(BoundedTextBuilder &output, const prometheus::DynamicSeriesDiagnostics &user,
                                  const prometheus::DynamicSeriesDiagnostics &provider,
                                  const prometheus::DynamicSeriesDiagnostics &sensitive_filter_model) noexcept {
    constexpr std::array<std::string_view, 3> kDynamicFamilies{kUserTokenUsageFamily, kProviderTokenUsageFamily,
                                                               kSensitiveFilterModelFamily};
    const std::array<std::uint64_t, 3> active_series{user.active_series, provider.active_series,
                                                     sensitive_filter_model.active_series};
    const std::array<std::uint64_t, 3> capacity{user.capacity, provider.capacity, sensitive_filter_model.capacity};
    const std::array<std::uint64_t, 3> storage_bytes{user.storage_bytes, provider.storage_bytes,
                                                     sensitive_filter_model.storage_bytes};
    const std::array<std::uint64_t, 3> evictions{user.evictions, provider.evictions, sensitive_filter_model.evictions};
    const std::array<std::uint64_t, 3> creation_failures{user.creation_failures, provider.creation_failures,
                                                         sensitive_filter_model.creation_failures};
    return append_labeled_metric(output, "ai_server_metrics_dynamic_active_series",
                                 "Active dynamic metric series per family.", "gauge", kDynamicFamilies,
                                 active_series) &&
           append_labeled_metric(output, "ai_server_metrics_dynamic_series_capacity",
                                 "Configured dynamic series capacity per family.", "gauge", kDynamicFamilies,
                                 capacity) &&
           append_labeled_metric(output, "ai_server_metrics_dynamic_storage_bytes",
                                 "Owned dynamic series label storage bytes per family.", "gauge", kDynamicFamilies,
                                 storage_bytes) &&
           append_labeled_metric(output, "ai_server_metrics_dynamic_evictions_total",
                                 "Dynamic metric series evicted by LRU capacity.", "counter", kDynamicFamilies,
                                 evictions) &&
           append_labeled_metric(output, "ai_server_metrics_dynamic_creation_failures_total",
                                 "Dynamic metric series creations rejected by capacity or allocation.", "counter",
                                 kDynamicFamilies, creation_failures);
}

} // namespace

void AiServerMetrics::Worker::request_started(LlmWireProtocol protocol) noexcept {
    inflight_[protocol_index(protocol)].inc();
}

void AiServerMetrics::Worker::request_finished(LlmWireProtocol protocol, const http::HttpResponseStats &response,
                                               std::chrono::microseconds duration) noexcept {
    const std::size_t index = protocol_index(protocol);
    inflight_[index].dec();
    requests_[index][request_result_index(response)].inc();
    request_duration_[index].observe(static_cast<std::uint64_t>(std::max<std::int64_t>(duration.count(), 0)));
}

void AiServerMetrics::Worker::provider_attempt(LlmWireProtocol protocol) noexcept {
    provider_attempts_[protocol_index(protocol)].inc();
}

void AiServerMetrics::Worker::provider_failure(LlmWireProtocol protocol) noexcept {
    provider_failures_[protocol_index(protocol)].inc();
}

void AiServerMetrics::Worker::provider_retry(LlmWireProtocol protocol) noexcept {
    provider_retries_[protocol_index(protocol)].inc();
}

void AiServerMetrics::Worker::provider_transport_failure(LlmWireProtocol protocol,
                                                         ProviderHttpErrorCode phase) noexcept {
    const std::size_t phase_index = static_cast<std::size_t>(phase);
    if (phase_index < static_cast<std::size_t>(ProviderHttpErrorCode::Count)) {
        provider_transport_failures_[protocol_index(protocol)][phase_index].inc();
    }
}

void AiServerMetrics::Worker::provider_attempts_skipped(LlmWireProtocol protocol, std::size_t count) noexcept {
    provider_attempts_skipped_[protocol_index(protocol)].add(count);
}

void AiServerMetrics::Worker::dns_backoff_hit(LlmWireProtocol protocol) noexcept {
    dns_backoff_hits_[protocol_index(protocol)].inc();
}

void AiServerMetrics::Worker::provider_circuit_open(LlmWireProtocol protocol) noexcept {
    provider_circuit_opens_[protocol_index(protocol)].inc();
}

void AiServerMetrics::Worker::route_key(LlmWireProtocol protocol, PromptRouteKeySource source) noexcept {
    const std::size_t source_index = static_cast<std::size_t>(source);
    if (source_index < kRouteKeySourceCount) {
        route_keys_[protocol_index(protocol)][source_index].inc();
    }
}

void AiServerMetrics::Worker::rate_limit_check(RateLimitCheckMetric result) noexcept {
    rate_limit_checks_[static_cast<std::size_t>(result)].inc();
}

void AiServerMetrics::Worker::rate_limit_settle(RateLimitSettleMetric result) noexcept {
    rate_limit_settles_[static_cast<std::size_t>(result)].inc();
}

void AiServerMetrics::Worker::sensitive_filter(LlmWireProtocol protocol, SensitiveFilterMode mode,
                                               SensitiveDetectOutcome outcome) noexcept {
    const std::size_t mode_index = mode == SensitiveFilterMode::DryRun ? 0 : 1;
    const std::size_t outcome_index = static_cast<std::size_t>(outcome);
    if (outcome_index >= sensitive_outcome_count()) {
        return;
    }
    sensitive_filters_[(protocol_index(protocol) * 2 + mode_index) * sensitive_outcome_count() + outcome_index].inc();
}

void AiServerMetrics::Worker::sensitive_filter_model(std::string_view model, SensitiveFilterMode mode,
                                                     SensitiveDetectOutcome outcome) noexcept {
    const std::size_t mode_index = mode == SensitiveFilterMode::DryRun ? 0 : 1;
    const std::size_t outcome_index = static_cast<std::size_t>(outcome);
    if (outcome_index >= sensitive_outcome_count() || model.empty()) {
        return;
    }
    FIBER_ASSERT(owner_ != nullptr && owner_->sensitive_filter_models_);
    // Best-effort model split over an LRU-bounded store: drops under capacity
    // pressure are acceptable because the protocol aggregate above is exact.
    (void) owner_->sensitive_filter_models_->inc(std::array<std::string_view, 3>{
            model, kSensitiveModeNames[mode_index], kSensitiveOutcomeNames[outcome_index]});
}

void AiServerMetrics::Worker::sensitive_filter_latency(LlmWireProtocol protocol,
                                                       std::chrono::microseconds duration) noexcept {
    sensitive_latency_[protocol_index(protocol)].observe(
            static_cast<std::uint64_t>(std::max<std::int64_t>(duration.count(), 0)));
}

void AiServerMetrics::Worker::sse_failure(LlmWireProtocol protocol) noexcept {
    sse_failures_[protocol_index(protocol)].inc();
}

void AiServerMetrics::Worker::sse_drain(LlmWireProtocol protocol, SseDrainMetric result) noexcept {
    sse_drains_[protocol_index(protocol)][static_cast<std::size_t>(result)].inc();
}

void AiServerMetrics::Worker::audit_generated() noexcept { audit_generated_.inc(); }

void AiServerMetrics::Worker::audit_generation_failed() noexcept { audit_generation_failures_.inc(); }

void AiServerMetrics::Worker::audit_capture_incomplete() noexcept { audit_capture_incomplete_.inc(); }

void AiServerMetrics::Worker::token_usage(std::string_view username, std::string_view model_name,
                                          std::string_view provider_name, LlmWireProtocol protocol,
                                          const LlmTokenUsage &usage) noexcept {
    FIBER_ASSERT(owner_ != nullptr);
    if (!usage.has_usage_fields()) {
        return;
    }
    FIBER_ASSERT(owner_->user_token_usage_ && owner_->provider_token_usage_);
    const std::string_view protocol_name = kProtocolNames[protocol_index(protocol)];
    const std::array<const std::optional<std::int64_t> *, kTokenTypes.size()> fields{&usage.in_cache, &usage.in_nocache,
                                                                                     &usage.out};
    for (std::size_t type = 0; type < kTokenTypes.size(); ++type) {
        const std::optional<std::int64_t> &tokens = *fields[type];
        if (!tokens || *tokens < 0) {
            continue;
        }
        const std::uint64_t delta = static_cast<std::uint64_t>(*tokens);
        token_totals_[type].add(delta);
        if (!owner_->user_token_usage_->add(std::array<std::string_view, 3>{username, model_name, kTokenTypes[type]},
                                            delta)) {
            token_usage_failures_[0].inc();
        }
        if (!owner_->provider_token_usage_->add(
                    std::array<std::string_view, 3>{provider_name, protocol_name, kTokenTypes[type]}, delta)) {
            token_usage_failures_[1].inc();
        }
    }
}

AiServerMetrics::AiServerMetrics(event::EventLoopGroup &workers) { valid_ = initialize(workers); }

AiServerMetrics::~AiServerMetrics() { FIBER_ASSERT(!valid_ || collecting_stopped_); }

bool AiServerMetrics::initialize(event::EventLoopGroup &worker_group) {
    constexpr std::array<std::string_view, 1> kProtocolLabel{"protocol"};
    constexpr std::array<std::string_view, 2> kRequestLabels{"protocol", "result"};
    constexpr std::array<std::string_view, 2> kTransportFailureLabels{"protocol", "phase"};
    constexpr std::array<std::string_view, 2> kSseDrainLabels{"protocol", "result"};
    constexpr std::array<std::string_view, 2> kRouteKeyLabels{"protocol", "source"};
    constexpr std::array<std::string_view, 1> kResultLabel{"result"};
    constexpr std::array<std::string_view, 4> kRequestResults{"success", "client_error", "server_error", "canceled"};
    constexpr std::array<std::string_view, 4> kCheckResults{"bypass", "allowed", "denied", "error"};
    constexpr std::array<std::string_view, 3> kSettleResults{"usage", "no_usage", "error"};
    constexpr std::array<std::string_view, 3> kSseDrainResults{"completed", "upstream_error", "timeout"};
    constexpr std::array<std::uint64_t, 15> kDurationBounds{
            1000,    5000,    10000,   25000,    50000,    100000,   250000,    500000,
            1000000, 2500000, 5000000, 10000000, 30000000, 60000000, 300000000,
    };

    auto requests = registry_.register_counter("ai_server_requests_total", "Completed LLM requests.", kRequestLabels);
    auto duration =
            registry_.register_histogram("ai_server_request_duration_seconds", "LLM request duration.", kDurationBounds,
                                         prometheus::HistogramUnit::Microseconds, kProtocolLabel);
    auto inflight = registry_.register_gauge("ai_server_requests_inflight", "In-flight LLM requests.",
                                             prometheus::GaugeReduction::Sum, kProtocolLabel);
    auto provider_attempts =
            registry_.register_counter("ai_server_provider_attempts_total", "Provider attempts.", kProtocolLabel);
    auto provider_failures = registry_.register_counter("ai_server_provider_failures_total",
                                                        "Failed Provider attempts.", kProtocolLabel);
    auto provider_retries = registry_.register_counter("ai_server_provider_retries_total", "Retried Provider attempts.",
                                                       kProtocolLabel);
    auto provider_transport_failures =
            registry_.register_counter("ai_server_provider_transport_failures_total",
                                       "Provider transport failures by phase.", kTransportFailureLabels);
    auto provider_attempts_skipped = registry_.register_counter(
            "ai_server_provider_attempts_skipped_total", "Provider attempts skipped by retry pruning.", kProtocolLabel);
    auto dns_backoff_hits =
            registry_.register_counter("ai_server_dns_backoff_hits_total",
                                       "Provider DNS lookups suppressed by transient timeout backoff.", kProtocolLabel);
    auto provider_circuit_opens = registry_.register_counter("ai_server_provider_circuit_opens_total",
                                                             "Provider circuit breaker openings.", kProtocolLabel);
    auto route_keys = registry_.register_counter("ai_server_route_keys_total", "Selected Provider route key sources.",
                                                 kRouteKeyLabels);
    auto rate_checks = registry_.register_counter("ai_server_rate_limit_checks_total",
                                                  "Token rate limit check outcomes.", kResultLabel);
    auto rate_settles = registry_.register_counter("ai_server_rate_limit_settlements_total",
                                                   "Token rate limit settlements.", kResultLabel);
    auto sse_failures = registry_.register_counter("ai_server_sse_failures_total", "SSE relay or delivery failures.",
                                                   kProtocolLabel);
    auto sse_drains = registry_.register_counter(
            "ai_server_sse_drains_total", "Upstream SSE drains after downstream delivery failure.", kSseDrainLabels);
    constexpr std::array<std::string_view, 7> response_results{"completed",   "failed",           "incomplete", "error",
                                                               "interrupted", "invalid_response", "aborted"};
    constexpr std::array<std::string_view, 4> response_fields{"store", "background", "previous_response_id",
                                                              "conversation"};
    auto responses_results = registry_.register_counter("ai_server_responses_results_total",
                                                        "Responses model and delivery outcomes.", kResultLabel);
    auto responses_rewrites = registry_.register_counter("ai_server_responses_policy_rewrites_total",
                                                         "Responses state requests normalized.",
                                                         std::array<std::string_view, 1>{"field"});
    constexpr std::array<std::string_view, 3> kSensitiveLabels{"protocol", "mode", "outcome"};
    auto sensitive_filters = registry_.register_counter("ai_server_sensitive_filter_total",
                                                        "Sensitive information filter outcomes.", kSensitiveLabels);
    auto sensitive_filter_models = registry_.register_counter(
            kSensitiveFilterModelMetric, "Sensitive information filter outcomes by model, mode, and outcome.",
            std::array<std::string_view, 3>{"model", "mode", "outcome"},
            prometheus::SeriesOptions{
                    .mode = prometheus::SeriesMode::Lru,
                    .max_series = kMaxSensitiveFilterModelSeries,
            });
    constexpr std::array<std::uint64_t, 10> kSensitiveLatencyBounds{
            1000, 5000, 10000, 25000, 50000, 100000, 250000, 500000, 1000000, 2000000,
    };
    auto sensitive_latency = registry_.register_histogram("ai_server_sensitive_filter_latency_seconds",
                                                          "Sensitive detection call latency.", kSensitiveLatencyBounds,
                                                          prometheus::HistogramUnit::Microseconds, kProtocolLabel);
    if (!responses_results || !responses_rewrites || !sensitive_filters || !sensitive_filter_models ||
        !sensitive_latency)
        return false;
    std::array<prometheus::SeriesId, kProtocolNames.size() * kSensitiveModeNames.size() * kSensitiveOutcomeNames.size()>
            sensitive_series;
    std::array<prometheus::SeriesId, kProtocolNames.size()> sensitive_latency_series;
    for (std::size_t protocol = 0; protocol < kProtocolNames.size(); ++protocol) {
        for (std::size_t mode = 0; mode < kSensitiveModeNames.size(); ++mode) {
            for (std::size_t outcome = 0; outcome < kSensitiveOutcomeNames.size(); ++outcome) {
                auto id = registry_.register_series(*sensitive_filters, std::array<std::string_view, 3>{
                                                                                kProtocolNames[protocol],
                                                                                kSensitiveModeNames[mode],
                                                                                kSensitiveOutcomeNames[outcome],
                                                                        });
                if (!id) {
                    return false;
                }
                sensitive_series[(protocol * kSensitiveModeNames.size() + mode) * kSensitiveOutcomeNames.size() +
                                 outcome] = *id;
            }
        }
        auto latency_id = registry_.register_series(*sensitive_latency,
                                                    std::array<std::string_view, 1>{kProtocolNames[protocol]});
        if (!latency_id) {
            return false;
        }
        sensitive_latency_series[protocol] = *latency_id;
    }
    std::array<prometheus::SeriesId, response_results.size()> response_result_series;
    std::array<prometheus::SeriesId, response_fields.size()> response_field_series;
    for (std::size_t i = 0; i < response_results.size(); ++i) {
        auto id = registry_.register_series(*responses_results, std::array<std::string_view, 1>{response_results[i]});
        if (!id)
            return false;
        response_result_series[i] = *id;
    }
    for (std::size_t i = 0; i < response_fields.size(); ++i) {
        auto id = registry_.register_series(*responses_rewrites, std::array<std::string_view, 1>{response_fields[i]});
        if (!id)
            return false;
        response_field_series[i] = *id;
    }
    auto embedding_usage = registry_.register_counter("ai_server_embedding_usage_total",
                                                      "Embedding responses with known or unknown usage.", kResultLabel);
    if (!embedding_usage)
        return false;
    std::array<prometheus::SeriesId, 2> embedding_usage_series;
    constexpr std::array<std::string_view, 2> embedding_usage_results{"known", "unknown"};
    for (std::size_t i = 0; i < embedding_usage_results.size(); ++i) {
        auto id = registry_.register_series(*embedding_usage,
                                            std::array<std::string_view, 1>{embedding_usage_results[i]});
        if (!id)
            return false;
        embedding_usage_series[i] = *id;
    }
    auto audit_generated =
            registry_.register_counter("ai_server_audit_generated_records_total", "LLM audit records generated.");
    auto audit_generation_failures = registry_.register_counter("ai_server_audit_generation_failures_total",
                                                                "LLM audit records discarded during generation.");
    auto audit_capture_incomplete = registry_.register_counter(
            "ai_server_audit_capture_incomplete_total", "LLM audit records with incomplete request observations.");
    auto token_totals = registry_.register_counter("ai_server_tokens_total", "LLM tokens by token type.",
                                                   std::array<std::string_view, 1>{"token_type"});
    auto token_usage_failures = registry_.register_counter("ai_server_token_usage_record_failures_total",
                                                           "Dynamic token usage records rejected by the metrics store.",
                                                           std::array<std::string_view, 1>{"family"});
    auto user_token_usage = registry_.register_counter(
            kUserTokenUsageMetric, "LLM tokens by authenticated username, logical model, and token type.",
            std::array<std::string_view, 3>{"username", "model", "token_type"},
            prometheus::SeriesOptions{
                    .mode = prometheus::SeriesMode::Lru,
                    .max_series = kMaxUserTokenUsageSeries,
            });
    auto provider_token_usage = registry_.register_counter(
            kProviderTokenUsageMetric, "LLM tokens by provider, wire protocol, and token type.",
            std::array<std::string_view, 3>{"provider_name", "protocol", "token_type"},
            prometheus::SeriesOptions{
                    .mode = prometheus::SeriesMode::Lru,
                    .max_series = kMaxProviderTokenUsageSeries,
            });
    if (!requests || !duration || !inflight || !provider_attempts || !provider_failures || !provider_retries ||
        !provider_transport_failures || !provider_attempts_skipped || !dns_backoff_hits || !provider_circuit_opens ||
        !route_keys || !rate_checks || !rate_settles || !sse_failures || !sse_drains || !audit_generated ||
        !audit_generation_failures || !audit_capture_incomplete || !token_totals || !token_usage_failures ||
        !user_token_usage || !provider_token_usage) {
        return false;
    }

    auto audit_generated_series = registry_.register_series(*audit_generated);
    auto audit_generation_failure_series = registry_.register_series(*audit_generation_failures);
    auto audit_capture_incomplete_series = registry_.register_series(*audit_capture_incomplete);
    if (!audit_generated_series || !audit_generation_failure_series || !audit_capture_incomplete_series) {
        return false;
    }

    std::array<prometheus::SeriesId, kTokenTypes.size()> token_total_series;
    for (std::size_t type = 0; type < kTokenTypes.size(); ++type) {
        auto series = registry_.register_series(*token_totals, std::array<std::string_view, 1>{kTokenTypes[type]});
        if (!series) {
            return false;
        }
        token_total_series[type] = *series;
    }
    constexpr std::array<std::string_view, 2> kTokenUsageFailureFamilies{"user", "provider"};
    std::array<prometheus::SeriesId, kTokenUsageFailureFamilies.size()> token_usage_failure_series;
    for (std::size_t i = 0; i < kTokenUsageFailureFamilies.size(); ++i) {
        auto series = registry_.register_series(*token_usage_failures,
                                                std::array<std::string_view, 1>{kTokenUsageFailureFamilies[i]});
        if (!series) {
            return false;
        }
        token_usage_failure_series[i] = *series;
    }

    std::array<std::array<prometheus::SeriesId, 4>, kProtocolNames.size()> request_series;
    std::array<prometheus::SeriesId, kProtocolNames.size()> duration_series;
    std::array<prometheus::SeriesId, kProtocolNames.size()> inflight_series;
    std::array<prometheus::SeriesId, kProtocolNames.size()> attempt_series;
    std::array<prometheus::SeriesId, kProtocolNames.size()> failure_series;
    std::array<prometheus::SeriesId, kProtocolNames.size()> retry_series;
    std::array<std::array<prometheus::SeriesId, kFailurePhases.size()>, kProtocolNames.size()> transport_failure_series;
    std::array<prometheus::SeriesId, kProtocolNames.size()> attempts_skipped_series;
    std::array<prometheus::SeriesId, kProtocolNames.size()> dns_backoff_hit_series;
    std::array<prometheus::SeriesId, kProtocolNames.size()> circuit_open_series;
    std::array<std::array<prometheus::SeriesId, kRouteKeySources.size()>, kProtocolNames.size()> route_key_series;
    std::array<prometheus::SeriesId, kProtocolNames.size()> sse_series;
    std::array<std::array<prometheus::SeriesId, 3>, kProtocolNames.size()> sse_drain_series;
    std::array<prometheus::SeriesId, 4> check_series;
    std::array<prometheus::SeriesId, 3> settle_series;
    for (std::size_t protocol = 0; protocol < kProtocolNames.size(); ++protocol) {
        for (std::size_t result = 0; result < kRequestResults.size(); ++result) {
            auto series = registry_.register_series(*requests, std::array<std::string_view, 2>{
                                                                       kProtocolNames[protocol],
                                                                       kRequestResults[result],
                                                               });
            if (!series) {
                return false;
            }
            request_series[protocol][result] = *series;
        }
        auto duration_id =
                registry_.register_series(*duration, std::array<std::string_view, 1>{kProtocolNames[protocol]});
        auto inflight_id =
                registry_.register_series(*inflight, std::array<std::string_view, 1>{kProtocolNames[protocol]});
        auto attempt_id = registry_.register_series(*provider_attempts,
                                                    std::array<std::string_view, 1>{kProtocolNames[protocol]});
        auto failure_id = registry_.register_series(*provider_failures,
                                                    std::array<std::string_view, 1>{kProtocolNames[protocol]});
        auto retry_id =
                registry_.register_series(*provider_retries, std::array<std::string_view, 1>{kProtocolNames[protocol]});
        auto attempts_skipped_id = registry_.register_series(*provider_attempts_skipped,
                                                             std::array<std::string_view, 1>{kProtocolNames[protocol]});
        auto dns_backoff_hit_id =
                registry_.register_series(*dns_backoff_hits, std::array<std::string_view, 1>{kProtocolNames[protocol]});
        auto circuit_open_id = registry_.register_series(*provider_circuit_opens,
                                                         std::array<std::string_view, 1>{kProtocolNames[protocol]});
        auto sse_id =
                registry_.register_series(*sse_failures, std::array<std::string_view, 1>{kProtocolNames[protocol]});
        if (!duration_id || !inflight_id || !attempt_id || !failure_id || !retry_id || !attempts_skipped_id ||
            !dns_backoff_hit_id || !circuit_open_id || !sse_id) {
            return false;
        }
        for (std::size_t source = 0; source < kRouteKeySources.size(); ++source) {
            auto route_key_id = registry_.register_series(
                    *route_keys, std::array<std::string_view, 2>{kProtocolNames[protocol], kRouteKeySources[source]});
            if (!route_key_id) {
                return false;
            }
            route_key_series[protocol][source] = *route_key_id;
        }
        for (std::size_t phase = 0; phase < kFailurePhases.size(); ++phase) {
            auto transport_failure_id = registry_.register_series(
                    *provider_transport_failures,
                    std::array<std::string_view, 2>{kProtocolNames[protocol], kFailurePhases[phase]});
            if (!transport_failure_id) {
                return false;
            }
            transport_failure_series[protocol][phase] = *transport_failure_id;
        }
        for (std::size_t result = 0; result < kSseDrainResults.size(); ++result) {
            auto drain_id = registry_.register_series(
                    *sse_drains, std::array<std::string_view, 2>{kProtocolNames[protocol], kSseDrainResults[result]});
            if (!drain_id) {
                return false;
            }
            sse_drain_series[protocol][result] = *drain_id;
        }
        duration_series[protocol] = *duration_id;
        inflight_series[protocol] = *inflight_id;
        attempt_series[protocol] = *attempt_id;
        failure_series[protocol] = *failure_id;
        retry_series[protocol] = *retry_id;
        attempts_skipped_series[protocol] = *attempts_skipped_id;
        dns_backoff_hit_series[protocol] = *dns_backoff_hit_id;
        circuit_open_series[protocol] = *circuit_open_id;
        sse_series[protocol] = *sse_id;
    }
    for (std::size_t i = 0; i < kCheckResults.size(); ++i) {
        auto series = registry_.register_series(*rate_checks, std::array<std::string_view, 1>{kCheckResults[i]});
        if (!series) {
            return false;
        }
        check_series[i] = *series;
    }
    for (std::size_t i = 0; i < kSettleResults.size(); ++i) {
        auto series = registry_.register_series(*rate_settles, std::array<std::string_view, 1>{kSettleResults[i]});
        if (!series) {
            return false;
        }
        settle_series[i] = *series;
    }

    std::vector<prometheus::ShardId> shard_ids;
    shard_ids.reserve(worker_group.size());
    for (std::size_t i = 0; i < worker_group.size(); ++i) {
        auto shard = registry_.add_shard(worker_group.at(i));
        if (!shard) {
            return false;
        }
        shard_ids.push_back(*shard);
    }
    if (!registry_.freeze()) {
        return false;
    }

    auto user_dynamic = registry_.dynamic_counter(*user_token_usage);
    auto provider_dynamic = registry_.dynamic_counter(*provider_token_usage);
    auto sensitive_models_dynamic = registry_.dynamic_counter(*sensitive_filter_models);
    if (!user_dynamic || !provider_dynamic || !sensitive_models_dynamic) {
        return false;
    }
    user_token_usage_.emplace(*user_dynamic);
    provider_token_usage_.emplace(*provider_dynamic);
    sensitive_filter_models_.emplace(*sensitive_models_dynamic);

    workers_.resize(worker_group.size());
    for (std::size_t worker_index = 0; worker_index < workers_.size(); ++worker_index) {
        prometheus::MetricsShard *shard = registry_.shard(shard_ids[worker_index]);
        if (!shard) {
            return false;
        }
        Worker &worker = workers_[worker_index];
        worker.owner_ = this;
        for (std::size_t i = 0; i < embedding_usage_series.size(); ++i) {
            auto value = shard->counter(embedding_usage_series[i]);
            if (!value)
                return false;
            worker.embedding_usage_[i] = *value;
        }
        for (std::size_t i = 0; i < response_results.size(); ++i) {
            auto value = shard->counter(response_result_series[i]);
            if (!value)
                return false;
            worker.responses_results_[i] = *value;
        }
        for (std::size_t i = 0; i < response_fields.size(); ++i) {
            auto value = shard->counter(response_field_series[i]);
            if (!value)
                return false;
            worker.responses_rewrites_[i] = *value;
        }
        auto audit_generated_value = shard->counter(*audit_generated_series);
        auto audit_generation_failure_value = shard->counter(*audit_generation_failure_series);
        auto audit_capture_incomplete_value = shard->counter(*audit_capture_incomplete_series);
        if (!audit_generated_value || !audit_generation_failure_value || !audit_capture_incomplete_value) {
            return false;
        }
        worker.audit_generated_ = *audit_generated_value;
        worker.audit_generation_failures_ = *audit_generation_failure_value;
        worker.audit_capture_incomplete_ = *audit_capture_incomplete_value;
        for (std::size_t i = 0; i < worker.sensitive_filters_.size(); ++i) {
            auto value = shard->counter(sensitive_series[i]);
            if (!value) {
                return false;
            }
            worker.sensitive_filters_[i] = *value;
        }
        for (std::size_t protocol = 0; protocol < kProtocolNames.size(); ++protocol) {
            auto value = shard->histogram(sensitive_latency_series[protocol]);
            if (!value) {
                return false;
            }
            worker.sensitive_latency_[protocol] = *value;
        }
        for (std::size_t protocol = 0; protocol < kProtocolNames.size(); ++protocol) {
            for (std::size_t result = 0; result < kRequestResults.size(); ++result) {
                auto value = shard->counter(request_series[protocol][result]);
                if (!value) {
                    return false;
                }
                worker.requests_[protocol][result] = *value;
            }
            auto duration_value = shard->histogram(duration_series[protocol]);
            auto inflight_value = shard->gauge(inflight_series[protocol]);
            auto attempt_value = shard->counter(attempt_series[protocol]);
            auto failure_value = shard->counter(failure_series[protocol]);
            auto retry_value = shard->counter(retry_series[protocol]);
            auto attempts_skipped_value = shard->counter(attempts_skipped_series[protocol]);
            auto dns_backoff_hit_value = shard->counter(dns_backoff_hit_series[protocol]);
            auto circuit_open_value = shard->counter(circuit_open_series[protocol]);
            auto sse_value = shard->counter(sse_series[protocol]);
            if (!duration_value || !inflight_value || !attempt_value || !failure_value || !retry_value ||
                !attempts_skipped_value || !dns_backoff_hit_value || !circuit_open_value || !sse_value) {
                return false;
            }
            worker.request_duration_[protocol] = *duration_value;
            worker.inflight_[protocol] = *inflight_value;
            worker.provider_attempts_[protocol] = *attempt_value;
            worker.provider_failures_[protocol] = *failure_value;
            worker.provider_retries_[protocol] = *retry_value;
            worker.provider_attempts_skipped_[protocol] = *attempts_skipped_value;
            worker.dns_backoff_hits_[protocol] = *dns_backoff_hit_value;
            worker.provider_circuit_opens_[protocol] = *circuit_open_value;
            for (std::size_t source = 0; source < kRouteKeySources.size(); ++source) {
                auto route_key_value = shard->counter(route_key_series[protocol][source]);
                if (!route_key_value) {
                    return false;
                }
                worker.route_keys_[protocol][source] = *route_key_value;
            }
            for (std::size_t phase = 0; phase < kFailurePhases.size(); ++phase) {
                auto transport_failure_value = shard->counter(transport_failure_series[protocol][phase]);
                if (!transport_failure_value) {
                    return false;
                }
                worker.provider_transport_failures_[protocol][phase] = *transport_failure_value;
            }
            worker.sse_failures_[protocol] = *sse_value;
            for (std::size_t result = 0; result < kSseDrainResults.size(); ++result) {
                auto drain_value = shard->counter(sse_drain_series[protocol][result]);
                if (!drain_value) {
                    return false;
                }
                worker.sse_drains_[protocol][result] = *drain_value;
            }
        }
        for (std::size_t i = 0; i < check_series.size(); ++i) {
            auto value = shard->counter(check_series[i]);
            if (!value) {
                return false;
            }
            worker.rate_limit_checks_[i] = *value;
        }
        for (std::size_t i = 0; i < settle_series.size(); ++i) {
            auto value = shard->counter(settle_series[i]);
            if (!value) {
                return false;
            }
            worker.rate_limit_settles_[i] = *value;
        }
        for (std::size_t type = 0; type < token_total_series.size(); ++type) {
            auto value = shard->counter(token_total_series[type]);
            if (!value) {
                return false;
            }
            worker.token_totals_[type] = *value;
        }
        for (std::size_t i = 0; i < token_usage_failure_series.size(); ++i) {
            auto value = shard->counter(token_usage_failure_series[i]);
            if (!value) {
                return false;
            }
            worker.token_usage_failures_[i] = *value;
        }
    }
    return true;
}

AiServerMetrics::Worker &AiServerMetrics::worker(std::size_t index) noexcept {
    FIBER_ASSERT(valid_);
    FIBER_ASSERT(index < workers_.size());
    return workers_[index];
}

void AiServerMetrics::set_config_generation(std::uint64_t generation) noexcept {
    std::uint64_t current = config_generation_.load(std::memory_order_relaxed);
    while (current < generation && !config_generation_.compare_exchange_weak(
                                           current, generation, std::memory_order_release, std::memory_order_relaxed)) {
    }
}

async::Task<common::IoResult<mem::IoBufChain>>
AiServerMetrics::collect(TokenRateLimiterStats limiter_stats, std::size_t cluster_nodes,
                         const log::AppenderStats *audit_stats, const LlmAuditDeliveryStats *audit_delivery_stats,
                         const SensitiveDetectorStats *sensitive_stats) noexcept {
    auto collected = co_await registry_.collect_text(prometheus::CollectOptions{
            .max_output_bytes = kMaxMetricsOutputBytes,
    });
    if (!collected) {
        co_return std::unexpected(collected.error());
    }
    FIBER_ASSERT(user_token_usage_ && provider_token_usage_);
    BoundedTextBuilder output(*collected, kMaxMetricsOutputBytes);
    if (!append_route_key_info(output) ||
        !append_gauge(output, "ai_server_config_generation", "Latest installed configuration generation.",
                      config_generation_.load(std::memory_order_acquire)) ||
        !append_gauge(output, "ai_server_rate_limit_entries", "Local token rate limiter entries.",
                      limiter_stats.limiter_count) ||
        !append_gauge(output, "ai_server_rate_limit_inflight", "Local token rate limiter in-flight sessions.",
                      limiter_stats.in_flight_count) ||
        !append_gauge(output, "ai_server_rate_limit_cluster_nodes", "Token rate limit shard ring nodes.",
                      cluster_nodes) ||
        !append_process_metrics(output) ||
        !append_dynamic_series_diagnostics(output, user_token_usage_->diagnostics(),
                                           provider_token_usage_->diagnostics(),
                                           sensitive_filter_models_->diagnostics())) {
        co_return std::unexpected(output.error());
    }
    if (audit_stats && (!append_counter(output, "ai_server_audit_written_records_total", "LLM audit records written.",
                                        audit_stats->written_records) ||
                        !append_counter(output, "ai_server_audit_written_bytes_total", "LLM audit bytes written.",
                                        audit_stats->written_bytes) ||
                        !append_counter(output, "ai_server_audit_dropped_records_total", "LLM audit records dropped.",
                                        audit_stats->dropped_records) ||
                        !append_counter(output, "ai_server_audit_write_failures_total", "LLM audit write failures.",
                                        audit_stats->write_errors) ||
                        !append_counter(output, "ai_server_audit_rotations_total", "LLM audit log rotations.",
                                        audit_stats->rotations) ||
                        !append_counter(output, "ai_server_audit_rotation_failures_total",
                                        "LLM audit rotation failures.", audit_stats->rotation_errors) ||
                        !append_counter(output, "ai_server_audit_reopen_failures_total", "LLM audit reopen failures.",
                                        audit_stats->reopen_errors) ||
                        !append_counter(output, "ai_server_audit_retention_failures_total",
                                        "LLM audit retention failures.", audit_stats->retention_errors) ||
                        !append_gauge(output, "ai_server_audit_active_file_bytes", "Current LLM audit file size.",
                                      audit_stats->active_file_bytes))) {
        co_return std::unexpected(output.error());
    }
    if (audit_delivery_stats &&
        (!append_counter(output, "ai_server_audit_http_queued_records_total", "LLM audit records queued for HTTP.",
                         audit_delivery_stats->queued_records) ||
         !append_counter(output, "ai_server_audit_http_delivered_records_total",
                         "LLM audit records accepted over HTTP.", audit_delivery_stats->delivered_records) ||
         !append_counter(output, "ai_server_audit_http_dropped_records_total",
                         "LLM audit records dropped by HTTP delivery.", audit_delivery_stats->dropped_records) ||
         !append_counter(output, "ai_server_audit_http_retryable_failures_total",
                         "Retryable LLM audit HTTP batch failures.", audit_delivery_stats->retryable_failures) ||
         !append_counter(output, "ai_server_audit_http_permanent_failures_total",
                         "Permanently rejected LLM audit HTTP batches.", audit_delivery_stats->permanent_failures) ||
         !append_gauge(output, "ai_server_audit_http_queue_bytes", "Queued LLM audit HTTP payload bytes.",
                       audit_delivery_stats->queue_bytes) ||
         !append_gauge(output, "ai_server_audit_http_endpoints", "Healthy console API audit endpoints.",
                       audit_delivery_stats->endpoint_count))) {
        co_return std::unexpected(output.error());
    }
    if (sensitive_stats && !append_gauge(output, "ai_server_sensitive_filter_endpoints",
                                         "Healthy sensitive detection endpoints.", sensitive_stats->endpoint_count)) {
        co_return std::unexpected(output.error());
    }
    co_return std::move(*collected);
}

void AiServerMetrics::stop_collecting() noexcept {
    if (!valid_ || collecting_stopped_) {
        return;
    }
    registry_.stop_collecting();
    collecting_stopped_ = true;
}

async::Task<void> AiServerMetrics::wait_for_idle() noexcept {
    if (valid_) {
        co_await registry_.wait_for_idle();
    }
}

} // namespace fiber::ai_server
