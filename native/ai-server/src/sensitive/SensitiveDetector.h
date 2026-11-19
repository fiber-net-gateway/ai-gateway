#ifndef FIBER_AI_SERVER_SENSITIVE_DETECTOR_H
#define FIBER_AI_SERVER_SENSITIVE_DETECTOR_H

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include <fiber/common/IoError.h>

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

// Stage at which a detection attempt ended in a failure outcome. Mirrors the
// provider failure-phase vocabulary: the name reaches CAT as the
// LLM.SensitiveError event name; never carries hit text.
enum class SensitiveDetectFailureStage : std::uint8_t {
    None, // no failure (allowed/blocked)
    Extract, // request-side text extraction failed before any call
    NoEndpoint, // naming plane empty or every instance ejected
    Oversize, // request would exceed the contract body budget
    Alloc, // local serialization/allocation failure
    Pool, // outbound connection pool acquire/emplace failure
    Connect, // TCP connect to the selected instance failed
    SendHeader, // request head write failed
    WriteBody, // request body write failed
    ReadHeader, // response head read failed (including timeout)
    Status, // non-200 detector response
    ReadBody, // response body read failed or exceeded the size bound
    Parse, // 200 with a malformed or invalid verdict payload
};

[[nodiscard]] constexpr std::string_view
sensitive_detect_failure_stage_name(SensitiveDetectFailureStage stage) noexcept {
    switch (stage) {
        case SensitiveDetectFailureStage::None:
            return "none";
        case SensitiveDetectFailureStage::Extract:
            return "extract";
        case SensitiveDetectFailureStage::NoEndpoint:
            return "no_endpoint";
        case SensitiveDetectFailureStage::Oversize:
            return "oversize";
        case SensitiveDetectFailureStage::Alloc:
            return "alloc";
        case SensitiveDetectFailureStage::Pool:
            return "pool";
        case SensitiveDetectFailureStage::Connect:
            return "connect";
        case SensitiveDetectFailureStage::SendHeader:
            return "send_header";
        case SensitiveDetectFailureStage::WriteBody:
            return "write_body";
        case SensitiveDetectFailureStage::ReadHeader:
            return "read_header";
        case SensitiveDetectFailureStage::Status:
            return "status";
        case SensitiveDetectFailureStage::ReadBody:
            return "read_body";
        case SensitiveDetectFailureStage::Parse:
            return "parse";
    }
    return "none";
}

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
// metrics or audit records (design doc section 9). The failure fields
// (endpoint/stage/io_error/status) are infrastructure metadata about the
// detector call, not user content.
struct SensitiveDetectResult {
    static constexpr std::size_t kMaxLabels = 16;
    static constexpr std::size_t kMaxLabelBytes = 256;
    static constexpr std::size_t kMaxRuleVersionBytes = 64;
    // "[ipv6-literal]:port" worst case is 49 bytes.
    static constexpr std::size_t kMaxEndpointBytes = 64;

    SensitiveDetectOutcome outcome = SensitiveDetectOutcome::Allowed;
    SensitiveDetectFailureStage failure_stage = SensitiveDetectFailureStage::None;
    common::IoErr io_error = common::IoErr::None;
    // Detector HTTP status when failure_stage is Status; 0 otherwise.
    int status = 0;
    bool sensitive = false;
    std::size_t hit_count = 0;
    // Selected instance as "ip:port" (bracketed for IPv6); empty when no
    // instance was ever selected.
    char endpoint[kMaxEndpointBytes]{};
    std::size_t endpoint_bytes = 0;
    // Comma-separated distinct label names, capped.
    char labels[kMaxLabelBytes]{};
    std::size_t label_bytes = 0;
    char rule_version[kMaxRuleVersionBytes]{};
    std::size_t rule_version_bytes = 0;

    [[nodiscard]] std::string_view labels_view() const noexcept { return {labels, label_bytes}; }
    [[nodiscard]] std::string_view rule_version_view() const noexcept { return {rule_version, rule_version_bytes}; }
    [[nodiscard]] std::string_view endpoint_view() const noexcept { return {endpoint, endpoint_bytes}; }

    void set_endpoint(std::string_view value) noexcept {
        const std::size_t copy = value.size() < kMaxEndpointBytes ? value.size() : kMaxEndpointBytes;
        for (std::size_t i = 0; i < copy; ++i) {
            endpoint[i] = value[i];
        }
        endpoint_bytes = copy;
    }
};

struct SensitiveDetectorStats {
    std::uint64_t endpoint_count = 0;
};

} // namespace fiber::ai_server

#endif // FIBER_AI_SERVER_SENSITIVE_DETECTOR_H
