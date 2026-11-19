#ifndef FIBER_AI_SERVER_SENSITIVE_DETECTOR_H
#define FIBER_AI_SERVER_SENSITIVE_DETECTOR_H

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace fiber::ai_server {

// Configuration and shared result vocabulary for the prompt sensitive-information
// detector (docs/sensitive-filter-design.md). The detection mode itself lives in
// LlmConfigSnapshot.h (SensitiveFilterMode) because it is compiled from the
// per-model models configuration.

struct SensitiveDetectorOptions {
    // Request path on the detector service (contract: /sensitive-app/api/v1/detect,
    // confirmed against the live daily-p2 instance 2026-11-19).
    std::string path{"/sensitive-app/api/v1/detect"};
    // Optional bearer token; empty disables the Authorization header.
    std::string token;
    std::chrono::milliseconds connect_timeout{1000};
    // Total budget for one detection call; there is no retry.
    std::chrono::milliseconds request_timeout{2000};
    // Upper bound on the summed UTF-8 byte size of extracted texts. Oversize
    // requests are not truncated and not sent.
    std::size_t max_text_bytes = 1024 * 1024;
    // Upper bound on the texts array offered to the service (tail merged).
    std::size_t max_text_segments = 1024;
    // Bounded response parse limit.
    std::size_t max_response_bytes = 64 * 1024;
    std::size_t max_idle_connections_per_group = 32;
    std::size_t max_idle_connections_total = 256;
    std::chrono::milliseconds idle_timeout{60000};
    // Instance circuit: consecutive failures before ejection, and the ejection
    // window. Connection-efficiency only; ejection never blocks requests.
    std::size_t instance_max_fails = 3;
    std::chrono::milliseconds instance_fail_timeout{30000};
};

enum class SensitiveDetectOutcome : std::uint8_t {
    Allowed,
    Blocked,
    Error,
    NoEndpoint,
    Oversize,
    Count,
};

struct SensitiveDetectMeta {
    // BT1 principal (trusted, gateway-side); empty when absent.
    std::string_view user;
    // Sanitized request User-Agent (untrusted client input); empty when absent.
    std::string_view user_agent;
    // Gateway correlation id, echoed by the service for cross-service tracing.
    std::string_view request_id;
};

// Fixed-capacity digest of one detection result. Only label names and counts
// are retained; hit text, offsets and replacement values never reach logs,
// metrics or audit records (design doc section 9).
struct SensitiveDetectResult {
    static constexpr std::size_t kMaxLabels = 16;
    static constexpr std::size_t kMaxLabelBytes = 256;
    static constexpr std::size_t kMaxRuleVersionBytes = 64;

    SensitiveDetectOutcome outcome = SensitiveDetectOutcome::Allowed;
    bool sensitive = false;
    std::size_t hit_count = 0;
    // Comma-separated distinct label names, capped.
    char labels[kMaxLabelBytes]{};
    std::size_t label_bytes = 0;
    char rule_version[kMaxRuleVersionBytes]{};
    std::size_t rule_version_bytes = 0;

    [[nodiscard]] std::string_view labels_view() const noexcept { return {labels, label_bytes}; }
    [[nodiscard]] std::string_view rule_version_view() const noexcept { return {rule_version, rule_version_bytes}; }
};

struct SensitiveDetectorStats {
    std::uint64_t endpoint_count = 0;
};

} // namespace fiber::ai_server

#endif // FIBER_AI_SERVER_SENSITIVE_DETECTOR_H
