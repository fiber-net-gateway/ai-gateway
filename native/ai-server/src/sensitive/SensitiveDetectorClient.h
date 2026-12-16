#ifndef FIBER_AI_SERVER_SENSITIVE_DETECTOR_CLIENT_H
#define FIBER_AI_SERVER_SENSITIVE_DETECTOR_CLIENT_H

#include "../discovery/SmoothWeightedRoundRobin.h"
#include "../observability/W3cTraceContext.h"
#include "SensitiveDetector.h"
#include "SensitiveTextExtractor.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include <fiber/async/Task.h>
#include <fiber/common/NonCopyable.h>
#include <fiber/common/NonMovable.h>
#include <fiber/http/StealableHttp1ConnectionPoolSet.h>
#include <fiber/nacos/NamingService.h>
#include <fiber/net/IpAddress.h>

namespace fiber::cat {
struct MessageTraceContext;
}

namespace fiber::event {
class EventLoopGroup;
}

namespace fiber::ai_server {

// HTTP client for the external sensitive-information detection service
// (docs/sensitive-app-detect-api.md). Endpoints come from the nacos naming
// plane and are swapped in from the nacos loop; each worker loop keeps its own
// smooth-weighted-round-robin selector, so request paths never hold locks
// longer than a shared_ptr copy. Connections come from the caller-supplied
// stealable HTTP/1 pool set (in production the provider connection pool —
// there is exactly one outbound pool per process); the owner must outlive this
// client and drain the pool only after request paths have quiesced.
//
// Failure semantics are fixed fail-open (design doc section 8): any transport,
// status or parse failure maps to outcome=Error and the request proceeds. The
// instance circuit (max_fails/fail_timeout) only keeps broken instances from
// burning the request budget; it never blocks traffic by itself.
class SensitiveDetectorClient final : public common::NonCopyable, public common::NonMovable {
public:
    SensitiveDetectorClient(event::EventLoopGroup &workers, http::StealableHttp1ConnectionPoolSet &pool,
                            SensitiveDetectorOptions options) noexcept;
    ~SensitiveDetectorClient();

    // Naming-plane entry point (nacos loop). Filters instances the same way
    // audit delivery does: healthy && enabled && weight > 0 && port != 0 &&
    // IP literal, ignoring cluster names.
    void update_endpoints(const std::shared_ptr<const nacos::ServiceInfo> &service) noexcept;
    void clear_endpoints() noexcept;

    [[nodiscard]] SensitiveDetectorStats stats() const noexcept;
    [[nodiscard]] const SensitiveDetectorOptions &options() const noexcept { return options_; }

    // One detection attempt over the extracted texts. Runs on a worker loop of
    // the group passed at construction; never retries. `pool` is the request
    // arena backing response parsing and any temporary copies. `cat_context`
    // and `w3c` propagate the request trace as HI-TRACE-ID/
    // HI-SPAN-ID-PARENT/HI-SPAN-ID/traceparent/tracestate headers (best
    // effort, same contract as the rate-limit remotes); propagation failure
    // never affects the verdict.
    [[nodiscard]] async::Task<SensitiveDetectResult> detect(const SensitiveTextExtraction &texts,
                                                            const SensitiveDetectMeta &meta, mem::BufPool &pool,
                                                            const cat::MessageTraceContext *cat_context = nullptr,
                                                            const W3cTraceContext &w3c = {}) noexcept;

private:
    struct Endpoint {
        net::IpAddress address;
        std::uint16_t port = 0;

        [[nodiscard]] bool operator==(const Endpoint &other) const noexcept = default;
    };

    using Selector = SmoothWeightedRoundRobin<Endpoint>;

    struct WorkerState {
        explicit WorkerState(const Selector::Options &selector_options) noexcept : selector(selector_options) {}

        Selector selector;
        std::uint64_t table_generation = 0;
    };

    struct Table {
        std::vector<Endpoint> endpoints;
        std::vector<double> weights;
    };

    [[nodiscard]] WorkerState &current_worker() noexcept;
    void refresh_worker_table(WorkerState &worker, std::uint64_t generation,
                              const std::shared_ptr<const Table> &table) noexcept;

    SensitiveDetectorOptions options_;
    // Borrowed; the single process-wide outbound HTTP/1 pool (provider pool).
    http::StealableHttp1ConnectionPoolSet *pool_ = nullptr;
    std::vector<std::unique_ptr<WorkerState>> worker_states_;
    mutable std::mutex mutex_;
    std::shared_ptr<const Table> table_;
    std::uint64_t table_generation_ = 0;
};

} // namespace fiber::ai_server

#endif // FIBER_AI_SERVER_SENSITIVE_DETECTOR_CLIENT_H
