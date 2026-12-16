#ifndef FIBER_AI_SERVER_W3C_TRACE_CONTEXT_H
#define FIBER_AI_SERVER_W3C_TRACE_CONTEXT_H

#include <cstddef>
#include <string_view>

namespace fiber::ai_server {

inline constexpr std::size_t kMaxAiServerTraceParentBytes = 256;
inline constexpr std::size_t kMaxAiServerTraceStateBytes = 512;

// The W3C Trace Context pair forwarded unchanged from the inbound request next to the CAT
// ids: `traceparent` (version 00 only) and `tracestate`. Both are optional and travel with
// the CAT context because remotes consume them only when the gateway's trace is propagated.
struct W3cTraceContext {
    std::string_view trace_parent;
    std::string_view trace_state;
};

} // namespace fiber::ai_server

#endif // FIBER_AI_SERVER_W3C_TRACE_CONTEXT_H
