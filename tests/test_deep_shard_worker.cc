#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "processors/deep_workers/deep_shard_worker.h"
#include "test_parquet_helpers.h"

namespace {

using namespace test_helpers;
using arrow::Type;
namespace fs = std::filesystem;

int64_t EncodeTicker(const char* s) {
    uint64_t raw = 0;
    for (int i = 0; i < 8; ++i)
        raw |= static_cast<uint64_t>(static_cast<uint8_t>(s[i])) << (8 * i);
    return static_cast<int64_t>(raw);
}

void CreateDeepSubdirs(const fs::path& root) {
    for (const char* sub : {"trades", "breaks", "official_prices", "price_level_updates", "book_l2"}) {
        fs::create_directories(root / sub);
    }
}

PriceLevelUpdateMsg MakeLevel(uint64_t seq, uint64_t ts, const char* sym, BookSide side, int64_t px, uint32_t sz,
                              uint8_t flags, uint8_t session = 1) {
    return {seq, ts, EncodeTicker(sym), px, sz, side, flags, session};
}

}  // namespace

TEST(DeepShardWorkerTest, WritesAllTablesWithSeqNumAndTracksPerTableSymbols) {
    TempDir tmp("deep_worker_all");
    CreateDeepSubdirs(tmp.path);

    DeepShardWorker w(2, tmp.path.string(), {.write_deltas = true, .book_depth = 2});
    w.Process(MakeLevel(1, 1000, "AAPL    ", BookSide::Buy, 1500000, 100, 0x01, 0x52));
    w.Process(MakeLevel(2, 1001, "AAPL    ", BookSide::Sell, 1500500, 200, 0x01, 0x52));
    w.Process(TradeReportMsg{1002, EncodeTicker("AAPL    "), 50, 1500200, 9001, 0x00, 0x52, 3});
    w.Process(TradeReportMsg{1003, EncodeTicker("MSFT    "), 75, 4100000, 9002, 0x80, 0x52, 4});
    w.Process(TradeBreakMsg{1004, EncodeTicker("MSFT    "), 75, 4100000, 9002, 0x80, 0x52, 5});
    w.Process(OfficialPriceMsg{1005, EncodeTicker("NVDA    "), 0x51, 8800000, 0x4D, 6});
    w.Close();
    w.Close();  // Idempotent close.

    EXPECT_EQ(w.Symbols(DeepTable::Trades), (std::vector<std::string>{"AAPL", "MSFT"}));
    EXPECT_EQ(w.Symbols(DeepTable::Breaks), (std::vector<std::string>{"MSFT"}));
    EXPECT_EQ(w.Symbols(DeepTable::OfficialPrices), (std::vector<std::string>{"NVDA"}));
    EXPECT_EQ(w.Symbols(DeepTable::PriceLevelUpdates), (std::vector<std::string>{"AAPL"}));
    EXPECT_EQ(w.Symbols(DeepTable::BookL2), (std::vector<std::string>{"AAPL"}));

    auto [trades, _t] = ReadParquet(tmp.path / "trades/trades_2.parquet");
    ASSERT_EQ(trades->num_rows(), 2);
    ExpectSchema(
        *trades->schema(),
        {"seq_num", "timestamp", "symbol", "size", "price", "trade_id", "sale_condition_flags", "session"},
        {Type::UINT64, Type::UINT64, Type::STRING, Type::UINT32, Type::INT64, Type::INT64, Type::UINT8, Type::UINT8});
    ExpectDeepTradeRow(*trades, 0, 3, 1002, "AAPL", 50, 1500200, 9001, 0x00, 0x52);
    ExpectDeepTradeRow(*trades, 1, 4, 1003, "MSFT", 75, 4100000, 9002, 0x80, 0x52);

    auto [breaks, _b] = ReadParquet(tmp.path / "breaks/breaks_2.parquet");
    ASSERT_EQ(breaks->num_rows(), 1);
    ExpectDeepTradeRow(*breaks, 0, 5, 1004, "MSFT", 75, 4100000, 9002, 0x80, 0x52);

    auto [official, _o] = ReadParquet(tmp.path / "official_prices/official_prices_2.parquet");
    ASSERT_EQ(official->num_rows(), 1);
    ExpectDeepOfficialRow(*official, 0, 6, 1005, "NVDA", 0x51, 8800000, 0x4D);

    auto [deltas, _d] = ReadParquet(tmp.path / "price_level_updates/price_level_updates_2.parquet");
    ASSERT_EQ(deltas->num_rows(), 2);
    ExpectPriceLevelRow(*deltas, 0, 1, 1000, "AAPL", 0, 1500000, 100, 0x01, 0x52);
    ExpectPriceLevelRow(*deltas, 1, 2, 1001, "AAPL", 1, 1500500, 200, 0x01, 0x52);

    auto [book, _l2] = ReadParquet(tmp.path / "book_l2/book_l2_2.parquet");
    ASSERT_EQ(book->num_rows(), 2);
    const std::vector<PriceLevel> bids1{{1500000, 100}};
    const std::vector<PriceLevel> asks2{{1500500, 200}};
    ExpectBookL2Row(*book, 0, 2, 1, 1000, "AAPL", bids1, {}, 0x52);
    ExpectBookL2Row(*book, 1, 2, 2, 1001, "AAPL", bids1, asks2, 0x52);
}

TEST(DeepShardWorkerTest, TopKDedupAndEventFlagsCompleteOnly) {
    TempDir tmp("deep_worker_dedup");
    CreateDeepSubdirs(tmp.path);

    DeepShardWorker w(0, tmp.path.string(), {.write_deltas = true, .book_depth = 2});
    // Coalesce 0x00 transition into single snapshot on 0x01.
    w.Process(MakeLevel(1, 100, "AAPL    ", BookSide::Buy, 10000, 100, 0x00));
    w.Process(MakeLevel(2, 101, "AAPL    ", BookSide::Buy, 10100, 200, 0x01));
    // Below top-2 changes and identical upserts are deduped.
    w.Process(MakeLevel(3, 102, "AAPL    ", BookSide::Buy, 9900, 300, 0x01));
    w.Process(MakeLevel(4, 103, "AAPL    ", BookSide::Buy, 9900, 350, 0x01));
    w.Process(MakeLevel(5, 104, "AAPL    ", BookSide::Buy, 10100, 200, 0x01));
    // Transient top-of-book mutation reverted before 0x01 is deduped.
    w.Process(MakeLevel(6, 105, "AAPL    ", BookSide::Buy, 10100, 999, 0x00));
    w.Process(MakeLevel(7, 106, "AAPL    ", BookSide::Buy, 10100, 200, 0x01));
    // Ask change emits snapshot #2; deleting best bid promotes 9900 into top-2 for snapshot #3.
    w.Process(MakeLevel(8, 107, "AAPL    ", BookSide::Sell, 10200, 50, 0x01));
    w.Process(MakeLevel(9, 108, "AAPL    ", BookSide::Buy, 10100, 0, 0x01));
    // Symbol with only 0x00 updates appears in deltas, not in book_l2.
    w.Process(MakeLevel(10, 109, "SPY     ", BookSide::Buy, 45000, 100, 0x00));
    w.Close();

    EXPECT_EQ(w.Symbols(DeepTable::PriceLevelUpdates), (std::vector<std::string>{"AAPL", "SPY"}));
    EXPECT_EQ(w.Symbols(DeepTable::BookL2), (std::vector<std::string>{"AAPL"}));

    auto [deltas, _d] = ReadParquet(tmp.path / "price_level_updates/price_level_updates_0.parquet");
    EXPECT_EQ(deltas->num_rows(), 10);

    auto [book, _b] = ReadParquet(tmp.path / "book_l2/book_l2_0.parquet");
    ASSERT_EQ(book->num_rows(), 3);
    const std::vector<PriceLevel> bids1{{10100, 200}, {10000, 100}};
    const std::vector<PriceLevel> bids3{{10000, 100}, {9900, 350}};
    const std::vector<PriceLevel> asks{{10200, 50}};
    ExpectBookL2Row(*book, 0, 2, 2, 101, "AAPL", bids1, {}, 1);
    ExpectBookL2Row(*book, 1, 2, 8, 107, "AAPL", bids1, asks, 1);
    ExpectBookL2Row(*book, 2, 2, 9, 108, "AAPL", bids3, asks, 1);
}

TEST(DeepShardWorkerTest, MidDayMissingLevelDeletesAndBookClear) {
    TempDir tmp("deep_worker_midday");
    CreateDeepSubdirs(tmp.path);

    DeepShardWorker w(0, tmp.path.string(), {.write_deltas = true, .book_depth = 2});
    // Missing-level deletes on empty book: safe, no book_l2 row emitted.
    w.Process(MakeLevel(1, 200, "AAPL    ", BookSide::Buy, 15000, 0, 0x01));
    w.Process(MakeLevel(2, 201, "AAPL    ", BookSide::Sell, 15100, 0, 0x01));
    // Populate then clear SPY; subsequent missing delete is deduped.
    w.Process(MakeLevel(3, 202, "SPY     ", BookSide::Buy, 40000, 0, 0x01));
    w.Process(MakeLevel(4, 203, "SPY     ", BookSide::Buy, 40000, 100, 0x01));
    w.Process(MakeLevel(5, 204, "SPY     ", BookSide::Buy, 40000, 0, 0x01));
    w.Process(MakeLevel(6, 205, "SPY     ", BookSide::Buy, 40000, 0, 0x01));
    w.Close();

    EXPECT_EQ(w.Symbols(DeepTable::PriceLevelUpdates), (std::vector<std::string>{"AAPL", "SPY"}));
    EXPECT_EQ(w.Symbols(DeepTable::BookL2), (std::vector<std::string>{"SPY"}));

    auto [book, _b] = ReadParquet(tmp.path / "book_l2/book_l2_0.parquet");
    ASSERT_EQ(book->num_rows(), 2);
    const std::vector<PriceLevel> spy_bid{{40000, 100}};
    ExpectBookL2Row(*book, 0, 2, 4, 203, "SPY", spy_bid, {}, 1);
    ExpectBookL2Row(*book, 1, 2, 5, 204, "SPY", {}, {}, 1);
}

TEST(DeepShardWorkerTest, OptionFlagsControlDeltasBookL2AndEmptyClose) {
    {
        TempDir tmp("deep_worker_no_deltas");
        CreateDeepSubdirs(tmp.path);
        DeepShardWorker w(0, tmp.path.string(), {.write_deltas = false, .book_depth = 2});
        w.Process(MakeLevel(1, 300, "AAPL    ", BookSide::Buy, 15000, 100, 0x01));
        w.Process(TradeReportMsg{301, EncodeTicker("MSFT    "), 10, 41000, 1, 0, 1, 2});
        w.Close();
        EXPECT_FALSE(fs::exists(tmp.path / "price_level_updates/price_level_updates_0.parquet"));
        EXPECT_TRUE(w.Symbols(DeepTable::PriceLevelUpdates).empty());
        EXPECT_EQ(w.Symbols(DeepTable::BookL2), (std::vector<std::string>{"AAPL"}));
        EXPECT_EQ(w.Symbols(DeepTable::Trades), (std::vector<std::string>{"MSFT"}));
        EXPECT_EQ(ReadParquet(tmp.path / "book_l2/book_l2_0.parquet").first->num_rows(), 1);
    }
    {
        TempDir tmp("deep_worker_depth0");
        CreateDeepSubdirs(tmp.path);
        DeepShardWorker w(0, tmp.path.string(), {.write_deltas = true, .book_depth = 0});
        w.Process(MakeLevel(1, 300, "AAPL    ", BookSide::Buy, 15000, 100, 0x01));
        w.Close();
        EXPECT_FALSE(fs::exists(tmp.path / "book_l2/book_l2_0.parquet"));
        EXPECT_TRUE(w.Symbols(DeepTable::BookL2).empty());
        EXPECT_EQ(w.Symbols(DeepTable::PriceLevelUpdates), (std::vector<std::string>{"AAPL"}));
        EXPECT_EQ(ReadParquet(tmp.path / "price_level_updates/price_level_updates_0.parquet").first->num_rows(), 1);
    }
    {
        TempDir tmp("deep_worker_both_off");
        CreateDeepSubdirs(tmp.path);
        DeepShardWorker w(0, tmp.path.string(), {.write_deltas = false, .book_depth = 0});
        w.Process(MakeLevel(1, 300, "AAPL    ", BookSide::Buy, 15000, 100, 0x01));
        w.Process(TradeReportMsg{301, EncodeTicker("MSFT    "), 10, 41000, 1, 0, 1, 2});
        w.Close();
        EXPECT_FALSE(fs::exists(tmp.path / "price_level_updates/price_level_updates_0.parquet"));
        EXPECT_FALSE(fs::exists(tmp.path / "book_l2/book_l2_0.parquet"));
        EXPECT_TRUE(w.Symbols(DeepTable::PriceLevelUpdates).empty());
        EXPECT_TRUE(w.Symbols(DeepTable::BookL2).empty());
        EXPECT_EQ(w.Symbols(DeepTable::Trades), (std::vector<std::string>{"MSFT"}));
    }
    {
        TempDir tmp("deep_worker_empty");
        CreateDeepSubdirs(tmp.path);
        DeepShardWorker(0, tmp.path.string()).Close();
        for (const char* sub : {"trades", "breaks", "official_prices", "price_level_updates", "book_l2"}) {
            EXPECT_TRUE(fs::is_empty(tmp.path / sub));
        }
    }
}
