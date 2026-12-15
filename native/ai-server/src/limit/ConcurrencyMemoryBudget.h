#ifndef FIBER_AI_SERVER_CONCURRENCY_MEMORY_BUDGET_H
#define FIBER_AI_SERVER_CONCURRENCY_MEMORY_BUDGET_H

#include <atomic>
#include <cstddef>

#include <fiber/common/NonCopyable.h>
#include <fiber/common/NonMovable.h>

namespace fiber::ai_server {

inline constexpr std::size_t kDefaultConcurrencyMemoryBudgetBytes = 128ULL * 1024ULL * 1024ULL;
inline constexpr std::size_t kDefaultConcurrencyLocalBudgetChunkBytes = 64ULL * 1024ULL;
inline constexpr std::size_t kDefaultConcurrencyLocalBudgetRetainLimitBytes = 128ULL * 1024ULL;

class ConcurrencyMemoryBudget final : public common::NonCopyable, public common::NonMovable {
public:
    explicit ConcurrencyMemoryBudget(std::size_t max_bytes = kDefaultConcurrencyMemoryBudgetBytes) noexcept :
        max_bytes_(max_bytes) {}
    ~ConcurrencyMemoryBudget();

    [[nodiscard]] bool try_reserve(std::size_t bytes) noexcept;
    [[nodiscard]] std::size_t try_reserve_up_to(std::size_t desired_bytes, std::size_t minimum_bytes) noexcept;
    void release(std::size_t bytes) noexcept;

    [[nodiscard]] std::size_t max_bytes() const noexcept { return max_bytes_; }
    [[nodiscard]] std::size_t used_bytes() const noexcept { return used_bytes_.load(std::memory_order_acquire); }

private:
    std::size_t max_bytes_ = kDefaultConcurrencyMemoryBudgetBytes;
    std::atomic<std::size_t> used_bytes_{0};
};

class LocalConcurrencyMemoryBudget final : public common::NonCopyable, public common::NonMovable {
public:
    explicit LocalConcurrencyMemoryBudget(
            ConcurrencyMemoryBudget &global_budget, std::size_t chunk_bytes = kDefaultConcurrencyLocalBudgetChunkBytes,
            std::size_t retain_limit_bytes = kDefaultConcurrencyLocalBudgetRetainLimitBytes) noexcept;
    ~LocalConcurrencyMemoryBudget();

    [[nodiscard]] bool try_reserve(std::size_t bytes) noexcept;
    void release(std::size_t bytes) noexcept;
    void flush() noexcept;

    [[nodiscard]] std::size_t used_bytes() const noexcept { return used_bytes_; }
    [[nodiscard]] std::size_t cached_reserve_bytes() const noexcept { return reserved_bytes_; }
    [[nodiscard]] std::size_t global_used_bytes() const noexcept { return global_->used_bytes(); }
    [[nodiscard]] std::size_t global_max_bytes() const noexcept { return global_->max_bytes(); }

private:
    ConcurrencyMemoryBudget *global_ = nullptr;
    std::size_t chunk_bytes_ = 0;
    std::size_t retain_limit_bytes_ = 0;
    std::size_t reserved_bytes_ = 0;
    std::size_t used_bytes_ = 0;
};

} // namespace fiber::ai_server

#endif // FIBER_AI_SERVER_CONCURRENCY_MEMORY_BUDGET_H
