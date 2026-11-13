#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "discovery/SmoothWeightedRoundRobin.h"

namespace {

using namespace std::chrono_literals;
using fiber::ai_server::SmoothWeightedRoundRobin;
using fiber::ai_server::SwrrSelectError;

struct Backend {
    std::string name;

    [[nodiscard]] bool operator==(const Backend &other) const noexcept = default;
};

using Selector = SmoothWeightedRoundRobin<Backend>;
using Weighted = Selector::WeightedInstance;
using Options = Selector::Options;

std::vector<Weighted> backends(std::vector<std::pair<std::string, double>> entries) {
    std::vector<Weighted> result;
    std::uint64_t token = 1;
    for (auto &[name, weight]: entries) {
        result.push_back(Weighted{
                .selection_token = token++,
                .instance = Backend{std::move(name)},
                .weight = weight,
        });
    }
    return result;
}

std::string select_and_report(Selector &selector, const Selector::TimePoint &now) {
    auto selection = selector.select({}, now);
    if (!selection) {
        return "none";
    }
    const std::string name = selection->instance().name;
    selection->report(true, now);
    return name;
}

TEST(SmoothWeightedRoundRobinTest, EqualWeightsInterleaveDeterministically) {
    Selector selector;
    ASSERT_TRUE(selector.update(backends({{"a", 1.0}, {"b", 1.0}, {"c", 1.0}})));
    const auto now = Selector::TimePoint{};

    // Smooth WRR spreads picks: a b c a b c for equal weights.
    EXPECT_EQ(select_and_report(selector, now), "a");
    EXPECT_EQ(select_and_report(selector, now), "b");
    EXPECT_EQ(select_and_report(selector, now), "c");
    EXPECT_EQ(select_and_report(selector, now), "a");
    EXPECT_EQ(select_and_report(selector, now), "b");
    EXPECT_EQ(select_and_report(selector, now), "c");
}

TEST(SmoothWeightedRoundRobinTest, WeightedFiveOneOneDistributesProportionally) {
    Selector selector;
    ASSERT_TRUE(selector.update(backends({{"heavy", 5.0}, {"left", 1.0}, {"right", 1.0}})));
    const auto now = Selector::TimePoint{};

    std::map<std::string, std::size_t> counts;
    for (std::size_t i = 0; i < 70; ++i) {
        ++counts[select_and_report(selector, now)];
    }
    EXPECT_EQ(counts["heavy"], 50u);
    EXPECT_EQ(counts["left"], 10u);
    EXPECT_EQ(counts["right"], 10u);
}

TEST(SmoothWeightedRoundRobinTest, UpdatePreservesStateForStableSelectionTokens) {
    Selector selector;
    ASSERT_TRUE(selector.update(backends({{"a", 1.0}, {"b", 1.0}})));
    const auto now = Selector::TimePoint{};
    ASSERT_EQ(select_and_report(selector, now), "a");

    // Same tokens, same definition: update() is a no-op that returns false and
    // keeps the SWRR state, so the next pick continues the a b interleave.
    EXPECT_FALSE(selector.update(backends({{"a", 1.0}, {"b", 1.0}})));
    EXPECT_EQ(select_and_report(selector, now), "b");

    // Replacing an instance (new token) restarts only its own state.
    std::vector<Weighted> replaced = backends({{"a", 1.0}, {"replacement", 1.0}});
    replaced[1].selection_token = 99;
    ASSERT_TRUE(selector.update(std::move(replaced)));
    EXPECT_EQ(select_and_report(selector, now), "a");
}

TEST(SmoothWeightedRoundRobinTest, ConsecutiveFailuresEjectAndRecoverAfterFailTimeout) {
    Selector selector(Options{
            .max_fails = 3,
            .fail_timeout = 30s,
    });
    ASSERT_TRUE(selector.update(backends({{"sole", 1.0}})));
    auto now = Selector::TimePoint{1s};

    for (std::size_t i = 0; i < 3; ++i) {
        auto selection = selector.select({}, now);
        ASSERT_TRUE(selection) << "ejected too early after " << i << " failures";
        EXPECT_EQ(selection->instance().name, "sole");
        selection->report(false, now);
    }
    {
        auto ejected = selector.select({}, now);
        ASSERT_FALSE(ejected);
        EXPECT_EQ(ejected.error(), SwrrSelectError::NoAvailableInstance);
    }

    // Inside the fail window the instance stays ejected; a success window
    // expiry (checked via a passing report) makes it selectable again.
    now += 31s;
    auto recovered = selector.select({}, now);
    ASSERT_TRUE(recovered) << "instance did not recover after fail_timeout";
    EXPECT_EQ(recovered->instance().name, "sole");
    recovered->report(true, now);
}

TEST(SmoothWeightedRoundRobinTest, EmptyTableYieldsNoConfiguredInstance) {
    Selector selector;
    // Explicit time: the no-clock overload needs a running event loop.
    auto selection = selector.select({}, Selector::TimePoint{});
    ASSERT_FALSE(selection);
    EXPECT_EQ(selection.error(), SwrrSelectError::NoConfiguredInstance);
    EXPECT_EQ(selector.configured_instance_count(), 0u);
}

TEST(SmoothWeightedRoundRobinTest, ExcludedSelectionTokensAreSkipped) {
    Selector selector;
    ASSERT_TRUE(selector.update(backends({{"a", 1.0}, {"b", 1.0}})));
    const auto now = Selector::TimePoint{};
    const std::uint64_t token_a = 1;

    for (std::size_t i = 0; i < 6; ++i) {
        auto selection = selector.select(std::span<const std::uint64_t>{&token_a, 1}, now);
        ASSERT_TRUE(selection) << "excluding one of two instances must always yield the other";
        EXPECT_EQ(selection->instance().name, "b");
        selection->report(true, now);
    }
}

} // namespace
