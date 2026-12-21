#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <random>
#include <thread>
#include <vector>

#include "book/order_book.h"

namespace {

std::vector<PriceLevel> ToVec(std::span<const PriceLevel> levels) {
    return {levels.begin(), levels.end()};
}

}  // namespace

TEST(OrderBookTest, EmptyBookDefaults) {
    OrderBook book;
    EXPECT_TRUE(book.Empty());
    EXPECT_TRUE(book.Bids().empty());
    EXPECT_TRUE(book.Asks().empty());
    EXPECT_EQ(book.BestBid(), std::nullopt);
    EXPECT_EQ(book.BestAsk(), std::nullopt);

    const auto snap = book.Snapshot(10);
    EXPECT_TRUE(snap.bids.empty());
    EXPECT_TRUE(snap.asks.empty());

    const auto zero_snap = book.Snapshot(0);
    EXPECT_TRUE(zero_snap.bids.empty());
    EXPECT_TRUE(zero_snap.asks.empty());
}

TEST(OrderBookTest, MaintainsSortedBidsDescendingAndAsksAscending) {
    OrderBook book;
    book.Upsert(BookSide::Buy, 10000, 100);
    book.Upsert(BookSide::Buy, 10200, 200);
    book.Upsert(BookSide::Buy, 9900, 300);
    book.Upsert(BookSide::Buy, 10100, 400);
    book.Upsert(BookSide::Buy, 10300, 500);

    book.Upsert(BookSide::Sell, 10600, 600);
    book.Upsert(BookSide::Sell, 10400, 700);
    book.Upsert(BookSide::Sell, 10800, 800);
    book.Upsert(BookSide::Sell, 10500, 900);

    EXPECT_FALSE(book.Empty());
    EXPECT_EQ(book.BestBid(), (PriceLevel{10300, 500}));
    EXPECT_EQ(book.BestAsk(), (PriceLevel{10400, 700}));

    const std::vector<PriceLevel> expected_bids = {
        {10300, 500}, {10200, 200}, {10100, 400}, {10000, 100}, {9900, 300},
    };
    const std::vector<PriceLevel> expected_asks = {
        {10400, 700},
        {10500, 900},
        {10600, 600},
        {10800, 800},
    };
    EXPECT_EQ(ToVec(book.Bids()), expected_bids);
    EXPECT_EQ(ToVec(book.Asks()), expected_asks);
}

TEST(OrderBookTest, UpsertUpdatesExistingLevelInPlaceWithoutDuplicates) {
    OrderBook book;
    book.Upsert(BookSide::Buy, 10000, 100);
    book.Upsert(BookSide::Buy, 10100, 200);
    book.Upsert(BookSide::Buy, 9900, 300);

    book.Upsert(BookSide::Buy, 10100, 250);
    book.Upsert(BookSide::Buy, 10000, 150);
    book.Upsert(BookSide::Buy, 9900, 350);

    const std::vector<PriceLevel> expected_bids = {{10100, 250}, {10000, 150}, {9900, 350}};
    EXPECT_EQ(ToVec(book.Bids()), expected_bids);

    book.Upsert(BookSide::Sell, 10200, 10);
    book.Upsert(BookSide::Sell, 10300, 20);
    book.Upsert(BookSide::Sell, 10200, 99);
    const std::vector<PriceLevel> expected_asks = {{10200, 99}, {10300, 20}};
    EXPECT_EQ(ToVec(book.Asks()), expected_asks);
}

TEST(OrderBookTest, DeleteRemovesLevelsAndHandlesMissingSafely) {
    OrderBook book;
    EXPECT_FALSE(book.Delete(BookSide::Buy, 10000));
    EXPECT_FALSE(book.Delete(BookSide::Sell, 10000));

    book.Upsert(BookSide::Buy, 10100, 100);
    book.Upsert(BookSide::Buy, 10000, 200);
    book.Upsert(BookSide::Buy, 9900, 300);

    EXPECT_FALSE(book.Delete(BookSide::Buy, 10200));
    EXPECT_FALSE(book.Delete(BookSide::Buy, 10050));
    EXPECT_FALSE(book.Delete(BookSide::Buy, 9800));
    EXPECT_FALSE(book.Delete(BookSide::Sell, 10100));
    EXPECT_EQ(book.Bids().size(), 3u);

    EXPECT_TRUE(book.Delete(BookSide::Buy, 10100));
    EXPECT_FALSE(book.Delete(BookSide::Buy, 10100));
    EXPECT_EQ(book.BestBid(), (PriceLevel{10000, 200}));

    EXPECT_TRUE(book.Delete(BookSide::Buy, 9900));
    EXPECT_EQ(ToVec(book.Bids()), (std::vector<PriceLevel>{{10000, 200}}));

    EXPECT_TRUE(book.Delete(BookSide::Buy, 10000));
    EXPECT_TRUE(book.Empty());
    EXPECT_EQ(book.BestBid(), std::nullopt);
}

TEST(OrderBookTest, ZeroSizeUpsertAndMidDayDeletesAreSafe) {
    OrderBook book;
    book.Apply(BookSide::Buy, 1500000, 0);
    book.Apply(BookSide::Sell, 1500500, 0);
    book.Upsert(BookSide::Buy, 1500000, 0);
    EXPECT_TRUE(book.Empty());

    book.Upsert(BookSide::Buy, 1500000, 400);
    book.Upsert(BookSide::Sell, 1500500, 600);
    book.Upsert(BookSide::Buy, 1500000, 0);
    book.Apply(BookSide::Sell, 1500500, 0);

    EXPECT_TRUE(book.Empty());
    EXPECT_TRUE(book.Bids().empty());
    EXPECT_TRUE(book.Asks().empty());
}

TEST(OrderBookTest, ApplyPriceLevelUpdateMsg) {
    OrderBook book;
    book.Apply(PriceLevelUpdateMsg{
        .seq_num = 1,
        .timestamp = 1000,
        .raw_symbol = 0x4141504c,
        .price = 1850000,
        .size = 300,
        .side = BookSide::Buy,
        .event_flags = 0x00,
        .session = 1,
    });
    book.Apply(PriceLevelUpdateMsg{
        .seq_num = 2,
        .timestamp = 1001,
        .raw_symbol = 0x4141504c,
        .price = 1850100,
        .size = 500,
        .side = BookSide::Sell,
        .event_flags = 0x01,
        .session = 1,
    });
    book.Apply(PriceLevelUpdateMsg{
        .seq_num = 3,
        .timestamp = 1002,
        .raw_symbol = 0x4141504c,
        .price = 1850000,
        .size = 0,
        .side = BookSide::Buy,
        .event_flags = 0x01,
        .session = 1,
    });

    EXPECT_EQ(book.BestBid(), std::nullopt);
    EXPECT_EQ(book.BestAsk(), (PriceLevel{1850100, 500}));
}

TEST(OrderBookTest, TopKSnapshotDepthBounds) {
    OrderBook book;
    for (int i = 0; i < 15; ++i) {
        book.Upsert(BookSide::Buy, 10000 + i * 10, static_cast<uint32_t>(100 + i));
    }
    for (int i = 0; i < 12; ++i) {
        book.Upsert(BookSide::Sell, 11000 + i * 10, static_cast<uint32_t>(200 + i));
    }

    EXPECT_EQ(book.Snapshot(0), (BookSnapshot{{}, {}}));

    const auto top1 = book.Snapshot(1);
    EXPECT_EQ(top1.bids, (std::vector<PriceLevel>{{10140, 114}}));
    EXPECT_EQ(top1.asks, (std::vector<PriceLevel>{{11000, 200}}));

    const auto top5 = book.Snapshot(5);
    EXPECT_EQ(top5.bids.size(), 5u);
    EXPECT_EQ(top5.asks.size(), 5u);
    EXPECT_EQ(top5.bids, ToVec(book.TopBids(5)));
    EXPECT_EQ(top5.asks, ToVec(book.TopAsks(5)));
    EXPECT_EQ(top5.bids.front(), (PriceLevel{10140, 114}));
    EXPECT_EQ(top5.bids.back(), (PriceLevel{10100, 110}));
    EXPECT_EQ(top5.asks.front(), (PriceLevel{11000, 200}));
    EXPECT_EQ(top5.asks.back(), (PriceLevel{11040, 204}));

    const auto oversized = book.Snapshot(50);
    EXPECT_EQ(oversized.bids.size(), 15u);
    EXPECT_EQ(oversized.asks.size(), 12u);

    const auto max_depth = book.Snapshot(std::numeric_limits<size_t>::max());
    EXPECT_EQ(max_depth, oversized);
}

TEST(OrderBookTest, SnapshotReuseAndDeepLevelChangeDetection) {
    OrderBook book;
    for (int i = 0; i < 12; ++i) {
        book.Upsert(BookSide::Buy, 10000 - i * 10, static_cast<uint32_t>(100 + i));
        book.Upsert(BookSide::Sell, 10100 + i * 10, static_cast<uint32_t>(200 + i));
    }

    BookSnapshot buf;
    book.Snapshot(10, buf);
    const BookSnapshot before = buf;

    // Modify level at index 11 (outside top 10): top-10 snapshot stays identical.
    book.Upsert(BookSide::Buy, 10000 - 110, 999);
    book.Snapshot(10, buf);
    EXPECT_EQ(buf, before);

    // Modify top level: top-10 snapshot changes.
    book.Upsert(BookSide::Buy, 10000, 777);
    book.Snapshot(10, buf);
    EXPECT_NE(buf, before);
    EXPECT_EQ(buf.bids.front(), (PriceLevel{10000, 777}));

    // Shrink book below depth and ensure buffer does not retain stale trailing entries.
    for (int i = 2; i < 12; ++i) {
        book.Delete(BookSide::Buy, 10000 - i * 10);
    }
    book.Snapshot(10, buf);
    EXPECT_EQ(buf.bids.size(), 2u);

    book.Clear();
    book.Snapshot(10, buf);
    EXPECT_TRUE(buf.bids.empty());
    EXPECT_TRUE(buf.asks.empty());
}

TEST(OrderBookTest, ExtremePricesAndSizesWithoutOverflow) {
    OrderBook book;
    const int64_t kMin = std::numeric_limits<int64_t>::min();
    const int64_t kMax = std::numeric_limits<int64_t>::max();
    const uint32_t kMaxSize = std::numeric_limits<uint32_t>::max();

    for (BookSide side : {BookSide::Buy, BookSide::Sell}) {
        book.Upsert(side, 0, 1);
        book.Upsert(side, kMin, kMaxSize);
        book.Upsert(side, kMax, 42);
        book.Upsert(side, -1, 7);
        book.Upsert(side, 1, 8);
    }

    const std::vector<PriceLevel> expected_bids = {
        {kMax, 42}, {1, 8}, {0, 1}, {-1, 7}, {kMin, kMaxSize},
    };
    const std::vector<PriceLevel> expected_asks = {
        {kMin, kMaxSize}, {-1, 7}, {0, 1}, {1, 8}, {kMax, 42},
    };
    EXPECT_EQ(ToVec(book.Bids()), expected_bids);
    EXPECT_EQ(ToVec(book.Asks()), expected_asks);

    EXPECT_TRUE(book.Delete(BookSide::Buy, kMin));
    EXPECT_TRUE(book.Delete(BookSide::Buy, kMax));
    EXPECT_TRUE(book.Delete(BookSide::Sell, kMin));
    EXPECT_TRUE(book.Delete(BookSide::Sell, kMax));
    EXPECT_EQ(book.BestBid(), (PriceLevel{1, 8}));
    EXPECT_EQ(book.BestAsk(), (PriceLevel{-1, 7}));
}

TEST(OrderBookTest, AllowsTransientCrossedOrLockedBook) {
    OrderBook book;
    book.Upsert(BookSide::Buy, 10500, 100);
    book.Upsert(BookSide::Sell, 10400, 200);
    EXPECT_EQ(book.BestBid(), (PriceLevel{10500, 100}));
    EXPECT_EQ(book.BestAsk(), (PriceLevel{10400, 200}));

    book.Upsert(BookSide::Sell, 10500, 300);
    book.Delete(BookSide::Sell, 10400);
    EXPECT_EQ(book.BestBid(), (PriceLevel{10500, 100}));
    EXPECT_EQ(book.BestAsk(), (PriceLevel{10500, 300}));
}

TEST(OrderBookTest, MatchesOrderedMapOracleUnderRandomOperations) {
    OrderBook book;
    std::map<int64_t, uint32_t, std::greater<>> oracle_bids;
    std::map<int64_t, uint32_t> oracle_asks;

    std::mt19937_64 rng(42);
    std::uniform_int_distribution<int> side_dist(0, 1);
    std::uniform_int_distribution<int64_t> price_dist(9900, 10100);
    std::uniform_int_distribution<int> op_dist(0, 9);
    std::uniform_int_distribution<uint32_t> size_dist(1, 5000);

    for (int step = 0; step < 5000; ++step) {
        const BookSide side = side_dist(rng) == 0 ? BookSide::Buy : BookSide::Sell;
        const int64_t price = price_dist(rng);
        const int op = op_dist(rng);

        if (op < 3) {
            const bool erased = book.Delete(side, price);
            if (side == BookSide::Buy) {
                EXPECT_EQ(erased, oracle_bids.erase(price) > 0);
            } else {
                EXPECT_EQ(erased, oracle_asks.erase(price) > 0);
            }
        } else if (op == 3) {
            book.Apply(side, price, 0);
            if (side == BookSide::Buy) {
                oracle_bids.erase(price);
            } else {
                oracle_asks.erase(price);
            }
        } else {
            const uint32_t size = size_dist(rng);
            book.Upsert(side, price, size);
            if (side == BookSide::Buy) {
                oracle_bids[price] = size;
            } else {
                oracle_asks[price] = size;
            }
        }

        if (step % 25 == 0 || step == 4999) {
            std::vector<PriceLevel> exp_bids;
            for (const auto& [p, s] : oracle_bids)
                exp_bids.push_back({p, s});
            std::vector<PriceLevel> exp_asks;
            for (const auto& [p, s] : oracle_asks)
                exp_asks.push_back({p, s});

            ASSERT_EQ(ToVec(book.Bids()), exp_bids);
            ASSERT_EQ(ToVec(book.Asks()), exp_asks);

            const auto snap = book.Snapshot(10);
            exp_bids.resize(std::min<size_t>(10, exp_bids.size()));
            exp_asks.resize(std::min<size_t>(10, exp_asks.size()));
            ASSERT_EQ(snap.bids, exp_bids);
            ASSERT_EQ(snap.asks, exp_asks);
        }
    }
}

TEST(OrderBookTest, IndependentPerSymbolBooksAcrossThreads) {
    constexpr int kThreads = 4;
    std::vector<OrderBook> books(kThreads);
    std::vector<std::thread> threads;
    threads.reserve(kThreads);

    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            OrderBook& book = books[static_cast<size_t>(t)];
            BookSnapshot snap;
            for (int i = 1; i <= 500; ++i) {
                book.Upsert(BookSide::Buy, 10000 + i, static_cast<uint32_t>(i));
                book.Upsert(BookSide::Sell, 20000 + i, static_cast<uint32_t>(i));
                if (i % 5 == 0) {
                    book.Delete(BookSide::Buy, 10000 + i - 2);
                    book.Snapshot(10, snap);
                }
            }
        });
    }
    for (auto& th : threads)
        th.join();

    for (const auto& book : books) {
        EXPECT_EQ(book.BestBid(), (PriceLevel{10500, 500}));
        EXPECT_EQ(book.BestAsk(), (PriceLevel{20001, 1}));
        EXPECT_EQ(book.Bids().size(), 400u);
        EXPECT_EQ(book.Asks().size(), 500u);
    }
}
