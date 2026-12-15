#include "ConcurrencyMemoryBudget.h"

#include <algorithm>
#include <limits>

#include <fiber/common/Assert.h>

namespace fiber::ai_server {

ConcurrencyMemoryBudget::~ConcurrencyMemoryBudget() { FIBER_ASSERT(used_bytes_.load(std::memory_order_acquire) == 0); }

bool ConcurrencyMemoryBudget::try_reserve(std::size_t bytes) noexcept {
    if (bytes == 0) {
        return true;
    }
    return try_reserve_up_to(bytes, bytes) == bytes;
}

std::size_t ConcurrencyMemoryBudget::try_reserve_up_to(std::size_t desired_bytes, std::size_t minimum_bytes) noexcept {
    FIBER_ASSERT(desired_bytes >= minimum_bytes);
    if (desired_bytes == 0) {
        return 0;
    }
    std::size_t current = used_bytes_.load(std::memory_order_relaxed);
    for (;;) {
        if (current >= max_bytes_) {
            return 0;
        }
        const std::size_t available = max_bytes_ - current;
        if (available < minimum_bytes) {
            return 0;
        }
        const std::size_t grant = std::min(desired_bytes, available);
        if (used_bytes_.compare_exchange_weak(current, current + grant, std::memory_order_acq_rel,
                                              std::memory_order_relaxed)) {
            return grant;
        }
    }
}

void ConcurrencyMemoryBudget::release(std::size_t bytes) noexcept {
    if (bytes == 0) {
        return;
    }
    const std::size_t previous = used_bytes_.fetch_sub(bytes, std::memory_order_acq_rel);
    FIBER_ASSERT(previous >= bytes);
}

LocalConcurrencyMemoryBudget::LocalConcurrencyMemoryBudget(ConcurrencyMemoryBudget &global_budget,
                                                           std::size_t chunk_bytes,
                                                           std::size_t retain_limit_bytes) noexcept :
    global_(&global_budget) {
    const std::size_t cap = global_budget.max_bytes() / 16;
    chunk_bytes_ = std::min(chunk_bytes, cap);
    retain_limit_bytes_ = std::min(retain_limit_bytes, cap * 2);
    if (retain_limit_bytes_ < chunk_bytes_) {
        retain_limit_bytes_ = chunk_bytes_;
    }
}

LocalConcurrencyMemoryBudget::~LocalConcurrencyMemoryBudget() {
    FIBER_ASSERT(used_bytes_ == 0);
    flush();
}

bool LocalConcurrencyMemoryBudget::try_reserve(std::size_t bytes) noexcept {
    if (bytes == 0) {
        return true;
    }
    if (bytes > std::numeric_limits<std::size_t>::max() - used_bytes_) {
        return false;
    }
    if (reserved_bytes_ >= bytes) {
        reserved_bytes_ -= bytes;
        used_bytes_ += bytes;
        return true;
    }
    const std::size_t deficit = bytes - reserved_bytes_;
    const std::size_t desired = std::max(deficit, chunk_bytes_);
    const std::size_t granted = global_->try_reserve_up_to(desired, deficit);
    if (granted == 0) {
        return false;
    }
    reserved_bytes_ = (reserved_bytes_ + granted) - bytes;
    used_bytes_ += bytes;
    return true;
}

void LocalConcurrencyMemoryBudget::release(std::size_t bytes) noexcept {
    if (bytes == 0) {
        return;
    }
    FIBER_ASSERT(used_bytes_ >= bytes);
    used_bytes_ -= bytes;
    reserved_bytes_ += bytes;
    if (reserved_bytes_ > retain_limit_bytes_) {
        const std::size_t return_bytes = reserved_bytes_ - chunk_bytes_;
        reserved_bytes_ -= return_bytes;
        global_->release(return_bytes);
    }
}

void LocalConcurrencyMemoryBudget::flush() noexcept {
    if (reserved_bytes_ == 0) {
        return;
    }
    global_->release(reserved_bytes_);
    reserved_bytes_ = 0;
}

} // namespace fiber::ai_server
