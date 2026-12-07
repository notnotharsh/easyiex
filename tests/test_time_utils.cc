#include <gtest/gtest.h>

#include <cstdint>

#include "utils/time_utils.h"

constexpr uint64_t kNs = 1'000'000'000ULL;

TEST(TimeUtils, EpochAndKnownEstEdtTimestamps) {
    EXPECT_EQ(ns_to_timestamp(0ULL), "1969-12-31 19:00:00.000000000");
    EXPECT_EQ(ns_to_timestamp(123'456'789ULL), "1969-12-31 19:00:00.123456789");
    EXPECT_EQ(ns_to_timestamp(1'705'329'000ULL * kNs + 500'000'000ULL), "2024-01-15 09:30:00.500000000");
    EXPECT_EQ(ns_to_timestamp(1'721'050'200ULL * kNs), "2024-07-15 09:30:00.000000000");
}

TEST(TimeUtils, DstBoundaries) {
    constexpr uint64_t kSpring = 1'710'054'000ULL * kNs;  // 2024-03-10 07:00 UTC
    EXPECT_EQ(ns_to_timestamp(kSpring - 1ULL), "2024-03-10 01:59:59.999999999");
    EXPECT_EQ(ns_to_timestamp(kSpring), "2024-03-10 03:00:00.000000000");
    constexpr uint64_t kFall = 1'730'613'600ULL * kNs;  // 2024-11-03 06:00 UTC
    EXPECT_EQ(ns_to_timestamp(kFall - 1ULL), "2024-11-03 01:59:59.999999999");
    EXPECT_EQ(ns_to_timestamp(kFall), "2024-11-03 01:00:00.000000000");
}
