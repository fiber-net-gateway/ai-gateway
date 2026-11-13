#ifndef FIBER_AI_SERVER_SENSITIVE_TEXT_EXTRACTOR_H
#define FIBER_AI_SERVER_SENSITIVE_TEXT_EXTRACTOR_H

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "../protocol/LlmWireProtocol.h"

#include <fiber/common/mem/BufPool.h>

namespace fiber::ai_server {

struct SensitiveTextSegment {
    const char *data = nullptr;
    std::uint32_t size = 0;

    [[nodiscard]] std::string_view view() const noexcept { return {data, size}; }
};

struct SensitiveTextExtraction {
    // Segment array allocated from the request pool; views point either into the
    // raw request body or into pool storage holding escape-decoded strings.
    SensitiveTextSegment *segments = nullptr;
    std::size_t segment_count = 0;
    std::size_t total_bytes = 0;
    // True when more texts than max_segments were present and the tail was
    // merged into the final segment (no text is ever dropped).
    bool tail_merged = false;
};

// Extracts the user-visible text of a parsed LLM request body for sensitive
// information detection (design doc section 6). `body` must be the contiguous
// JSON body the gateway parsed; the walk is bounded by the JSON grammar.
// `max_segments` bounds the produced texts array (the tail is merged into the
// final segment, never dropped) and `max_bytes` bounds the merge buffer so an
// unbounded message count cannot inflate allocations. On success returns true
// and fills `out` (the caller checks `total_bytes` against its oversize limit);
// on parse or allocation failure returns false and the caller treats detection
// as errored (fixed fail-open).
[[nodiscard]] bool extract_sensitive_texts(LlmWireProtocol protocol, std::string_view body, mem::BufPool &pool,
                                           std::size_t max_segments, std::size_t max_bytes,
                                           SensitiveTextExtraction &out) noexcept;

} // namespace fiber::ai_server

#endif // FIBER_AI_SERVER_SENSITIVE_TEXT_EXTRACTOR_H
