#ifndef FIBER_AI_SERVER_CONCURRENCY_LIMIT_REMOTE_CLIENT_H
#define FIBER_AI_SERVER_CONCURRENCY_LIMIT_REMOTE_CLIENT_H

#include "ConcurrencyLimitCoordinator.h"
#include "ConcurrencyLimitHttpCodec.h"

#include <chrono>
#include <expected>
#include <optional>
#include <string_view>

#include <fiber/async/Task.h>
#include <fiber/common/NonCopyable.h>
#include <fiber/common/NonMovable.h>
#include <fiber/event/EventLoopGroup.h>
#include <fiber/http/StealableHttp1ConnectionPoolSet.h>

namespace fiber::ai_server {

struct ConcurrencyRemoteClientOptions {
    std::chrono::milliseconds record_timeout{1000};
    std::chrono::milliseconds sync_timeout{2000};
};

class ConcurrencyLimitRemoteClient final : public ConcurrencyLimitRemoteTransport,
                                           public common::NonCopyable,
                                           public common::NonMovable {
public:
    explicit ConcurrencyLimitRemoteClient(event::EventLoopGroup &workers,
                                          ConcurrencyRemoteClientOptions options = {}) noexcept;
    explicit ConcurrencyLimitRemoteClient(http::StealableHttp1ConnectionPoolSet &shared_pool,
                                          ConcurrencyRemoteClientOptions options = {}) noexcept;
    ~ConcurrencyLimitRemoteClient() override;

    [[nodiscard]] bool init() noexcept;
    [[nodiscard]] async::Task<void> shutdown() noexcept;

    [[nodiscard]] async::Task<std::expected<ConcurrencyRecordResult, ConcurrencyError>>
    record(const RateLimitNode &owner, const ConcurrencyRemoteRecordRequest &request,
           const cat::MessageTraceContext *cat_context = nullptr, std::string_view trace_state = {}) noexcept override;

    [[nodiscard]] async::Task<std::expected<ConcurrencySyncResult, ConcurrencyError>>
    sync(const RateLimitNode &owner, const ConcurrencyRemoteSyncRequest &request,
         const cat::MessageTraceContext *cat_context = nullptr, std::string_view trace_state = {}) noexcept override;

private:
    ConcurrencyRemoteClientOptions options_;
    std::optional<http::StealableHttp1ConnectionPoolSet> owned_pool_;
    http::StealableHttp1ConnectionPoolSet *pool_ = nullptr;
    bool initialized_ = false;
};

} // namespace fiber::ai_server

#endif // FIBER_AI_SERVER_CONCURRENCY_LIMIT_REMOTE_CLIENT_H
