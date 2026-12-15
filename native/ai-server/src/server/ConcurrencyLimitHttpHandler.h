#ifndef FIBER_AI_SERVER_CONCURRENCY_LIMIT_HTTP_HANDLER_H
#define FIBER_AI_SERVER_CONCURRENCY_LIMIT_HTTP_HANDLER_H

#include "../limit/ConcurrencyLimitService.h"

#include <fiber/async/Task.h>

namespace fiber::http {
class HttpExchange;
}

namespace fiber::ai_server {

class AiServerCatRequest;

class ConcurrencyLimitHttpHandler {
public:
    explicit ConcurrencyLimitHttpHandler(ConcurrencyLimitService &service,
                                         AiServerCatRequest *cat_request = nullptr) noexcept :
        service_(&service), cat_request_(cat_request) {}

    [[nodiscard]] async::Task<void> handle_record(http::HttpExchange &exchange) noexcept;
    [[nodiscard]] async::Task<void> handle_sync(http::HttpExchange &exchange) noexcept;

private:
    ConcurrencyLimitService *service_ = nullptr;
    AiServerCatRequest *cat_request_ = nullptr;
};

} // namespace fiber::ai_server

#endif // FIBER_AI_SERVER_CONCURRENCY_LIMIT_HTTP_HANDLER_H
