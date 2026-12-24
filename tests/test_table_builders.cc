#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

#include "book/order_book.h"
#include "persistence/book_l2_table_builder.h"
#include "persistence/official_price_table_builder.h"
#include "persistence/price_level_update_table_builder.h"
#include "persistence/quote_update_table_builder.h"
#include "persistence/trade_break_table_builder.h"
#include "persistence/trade_report_table_builder.h"
#include "test_parquet_helpers.h"

using namespace test_helpers;
using arrow::Type;

TEST(TableBuilders, EmptyCloseDoesNotWriteFiles) {
    TempDir tmp("builders_empty");
    std::vector<std::string> syms;
    QuoteUpdateTableBuilder(syms, (tmp.path / "q.parquet").string(), 2).Close();
    TradeReportTableBuilder(syms, (tmp.path / "tr.parquet").string(), 2).Close();
    TradeBreakTableBuilder(syms, (tmp.path / "tb.parquet").string(), 2).Close();
    OfficialPriceTableBuilder(syms, (tmp.path / "op.parquet").string(), 2).Close();
    PriceLevelUpdateTableBuilder(syms, (tmp.path / "plu.parquet").string(), 2).Close();
    BookL2TableBuilder(syms, (tmp.path / "book_l2.parquet").string(), 10, 2).Close();
    EXPECT_TRUE(std::filesystem::is_empty(tmp.path));
}

TEST(TableBuilders, QuoteUpdateMultiRowGroupGrowingDictAndSchema) {
    TempDir tmp("builder_quotes");
    const auto path = tmp.path / "quotes.parquet";
    std::vector<std::string> syms{"AAPL"};
    QuoteUpdateTableBuilder b(syms, path.string(), /*flush_threshold=*/2);
    b.AddRow({1000, 0, 100, 1502500, 1502600, 200, 0x00, 0x52});
    b.AddRow({2000, 0, 150, 1502550, 1502650, 250, 0x80, 0x52});
    syms.push_back("SPY");
    b.AddRow({3000, 1, 300, 4500000, 4500100, 400, 0x40, 0x4D});
    b.Close();
    auto [table, rgs] = ReadParquet(path);
    EXPECT_EQ(rgs, 2);
    ASSERT_EQ(table->num_rows(), 3);
    ExpectSchema(
        *table->schema(), {"timestamp", "symbol", "bid_size", "bid_price", "ask_price", "ask_size", "flags", "session"},
        {Type::UINT64, Type::STRING, Type::UINT32, Type::INT64, Type::INT64, Type::UINT32, Type::UINT8, Type::UINT8});
    ExpectQuoteRow(*table, 0, 1000, "AAPL", 100, 1502500, 1502600, 200, 0x00, 0x52);
    ExpectQuoteRow(*table, 1, 2000, "AAPL", 150, 1502550, 1502650, 250, 0x80, 0x52);
    ExpectQuoteRow(*table, 2, 3000, "SPY", 300, 4500000, 4500100, 400, 0x40, 0x4D);
}

TEST(TableBuilders, TradeReportAndBreakMultiRowGroupGrowingDict) {
    auto verify = []<typename BuilderT>(const std::string& name) {
        TempDir tmp(name);
        const auto path = tmp.path / (name + ".parquet");
        std::vector<std::string> syms{"AAPL"};
        BuilderT b(syms, path.string(), /*flush_threshold=*/2);
        b.AddRow({100, 0, 50, 1502500, 9001, 0x00, 0x52});
        b.AddRow({200, 0, 75, 1502600, 9002, 0x80, 0x52});
        syms.push_back("NVDA");
        b.AddRow({300, 1, 120, 8801000, 9003, 0x08, 0x4D});
        b.Close();
        auto [table, rgs] = ReadParquet(path);
        EXPECT_EQ(rgs, 2);
        ASSERT_EQ(table->num_rows(), 3);
        ExpectSchema(*table->schema(),
                     {"timestamp", "symbol", "size", "price", "trade_id", "sale_condition_flags", "session"},
                     {Type::UINT64, Type::STRING, Type::UINT32, Type::INT64, Type::INT64, Type::UINT8, Type::UINT8});
        ExpectTradeRow(*table, 0, 100, "AAPL", 50, 1502500, 9001, 0x00, 0x52);
        ExpectTradeRow(*table, 1, 200, "AAPL", 75, 1502600, 9002, 0x80, 0x52);
        ExpectTradeRow(*table, 2, 300, "NVDA", 120, 8801000, 9003, 0x08, 0x4D);
    };
    verify.template operator()<TradeReportTableBuilder>("builder_trades");
    verify.template operator()<TradeBreakTableBuilder>("builder_breaks");
}

TEST(TableBuilders, TradeAndOfficialOptionalSeqNumColumn) {
    TempDir tmp("builder_optional_seq_num");
    std::vector<std::string> syms{"AAPL"};

    TradeReportTableBuilder(syms, (tmp.path / "empty_tr.parquet").string(), 2, true).Close();
    TradeBreakTableBuilder(syms, (tmp.path / "empty_tb.parquet").string(), 2, true).Close();
    OfficialPriceTableBuilder(syms, (tmp.path / "empty_op.parquet").string(), 2, true).Close();
    EXPECT_TRUE(std::filesystem::is_empty(tmp.path));

    auto verify_trade = [&]<typename BuilderT>(const std::string& filename, uint64_t seq0, uint64_t seq1) {
        std::vector<std::string> local_syms{"AAPL"};
        const auto path = tmp.path / filename;
        BuilderT b(local_syms, path.string(), /*flush_threshold=*/1, /*include_seq_num=*/true);
        b.AddRow({100, 0, 50, 1502500, 9001, 0x00, 1, seq0});
        local_syms.push_back("MSFT");
        b.AddRow({200, 1, 75, 3102600, 9002, 0x80, 2, seq1});
        b.Close();
        b.Close();
        auto [table, rgs] = ReadParquet(path);
        EXPECT_EQ(rgs, 2);
        ASSERT_EQ(table->num_rows(), 2);
        ExpectSchema(*table->schema(),
                     {"seq_num", "timestamp", "symbol", "size", "price", "trade_id", "sale_condition_flags", "session"},
                     {Type::UINT64, Type::UINT64, Type::STRING, Type::UINT32, Type::INT64, Type::INT64, Type::UINT8,
                      Type::UINT8});
        ExpectDeepTradeRow(*table, 0, seq0, 100, "AAPL", 50, 1502500, 9001, 0x00, 1);
        ExpectDeepTradeRow(*table, 1, seq1, 200, "MSFT", 75, 3102600, 9002, 0x80, 2);
    };
    verify_trade.template operator()<TradeReportTableBuilder>("trades_seq.parquet", 41, 42);
    verify_trade.template operator()<TradeBreakTableBuilder>("breaks_seq.parquet", 51, 52);

    {
        const auto path = tmp.path / "official_seq.parquet";
        OfficialPriceTableBuilder b(syms, path.string(), /*flush_threshold=*/1, /*include_seq_num=*/true);
        b.AddRow({400, 0, 0x51, 1500000, 1, 61});
        syms.push_back("MSFT");
        b.AddRow({500, 1, 0x4D, 3100000, 2, std::numeric_limits<uint64_t>::max()});
        b.Close();
        b.Close();
        auto [table, rgs] = ReadParquet(path);
        EXPECT_EQ(rgs, 2);
        ASSERT_EQ(table->num_rows(), 2);
        ExpectSchema(*table->schema(), {"seq_num", "timestamp", "symbol", "price_type", "price", "session"},
                     {Type::UINT64, Type::UINT64, Type::STRING, Type::UINT8, Type::INT64, Type::UINT8});
        ExpectDeepOfficialRow(*table, 0, 61, 400, "AAPL", 0x51, 1500000, 1);
        ExpectDeepOfficialRow(*table, 1, std::numeric_limits<uint64_t>::max(), 500, "MSFT", 0x4D, 3100000, 2);
    }
}

TEST(TableBuilders, OfficialPriceMultiRowGroupGrowingDictAndSchema) {
    TempDir tmp("builder_official");
    const auto path = tmp.path / "official.parquet";
    std::vector<std::string> syms{"IWM"};
    OfficialPriceTableBuilder b(syms, path.string(), /*flush_threshold=*/1);
    b.AddRow({500, 0, 0x51, 2005000, 0x52});
    syms.push_back("DIA");
    b.AddRow({600, 1, 0x4D, 3907500, 0x4D});
    b.Close();
    auto [table, rgs] = ReadParquet(path);
    EXPECT_EQ(rgs, 2);
    ASSERT_EQ(table->num_rows(), 2);
    ExpectSchema(*table->schema(), {"timestamp", "symbol", "price_type", "price", "session"},
                 {Type::UINT64, Type::STRING, Type::UINT8, Type::INT64, Type::UINT8});
    ExpectOfficialRow(*table, 0, 500, "IWM", 0x51, 2005000, 0x52);
    ExpectOfficialRow(*table, 1, 600, "DIA", 0x4D, 3907500, 0x4D);
}

TEST(TableBuilders, PriceLevelUpdateMultiRowGroupGrowingDictAndSchema) {
    TempDir tmp("builder_price_level");
    const auto path = tmp.path / "price_level_updates.parquet";
    std::vector<std::string> syms{"AAPL"};
    PriceLevelUpdateTableBuilder b(syms, path.string(), /*flush_threshold=*/2);
    b.AddRow({1, 1000, 0, BookSide::Buy, 1502500, 200, 0x00, 1});
    b.AddRow({2, 2000, 0, BookSide::Sell, 1503500, 0, 0x01, 1});
    syms.push_back("SPY");
    b.AddRow({3, 3000, 1, BookSide::Buy, 4500000, 350, 0x01, 2});
    b.Close();
    auto [table, rgs] = ReadParquet(path);
    EXPECT_EQ(rgs, 2);
    ASSERT_EQ(table->num_rows(), 3);
    ExpectSchema(
        *table->schema(), {"seq_num", "timestamp", "symbol", "side", "price", "size", "event_flags", "session"},
        {Type::UINT64, Type::UINT64, Type::STRING, Type::UINT8, Type::INT64, Type::UINT32, Type::UINT8, Type::UINT8});
    ExpectPriceLevelRow(*table, 0, 1, 1000, "AAPL", 0, 1502500, 200, 0x00, 1);
    ExpectPriceLevelRow(*table, 1, 2, 2000, "AAPL", 1, 1503500, 0, 0x01, 1);
    ExpectPriceLevelRow(*table, 2, 3, 3000, "SPY", 0, 4500000, 350, 0x01, 2);
}

TEST(TableBuilders, BookL2MultiRowGroupGrowingDictNullPaddingAndTruncation) {
    TempDir tmp("builder_book_l2");
    const auto path = tmp.path / "book_l2.parquet";
    std::vector<std::string> syms{"AAPL"};
    constexpr size_t kDepth = 3;
    BookL2TableBuilder b(syms, path.string(), kDepth, /*flush_threshold=*/2);
    EXPECT_EQ(b.Depth(), kDepth);

    const std::vector<PriceLevel> bids0 = {{1502500, 200}, {1502400, 150}};
    const std::vector<PriceLevel> asks0 = {{1502600, 300}};
    b.AddRow({1, 1000, 0, bids0, asks0, 1});

    const std::vector<PriceLevel> bids1 = {{1502500, 250}, {1502400, 150}, {1502300, 100}, {1502200, 50}};
    const std::vector<PriceLevel> asks1 = {{1502600, 300}, {1502700, 400}, {1502800, 500}};
    b.AddRow({2, 2000, 0, bids1, asks1, 1});

    syms.push_back("SPY");
    const std::vector<PriceLevel> empty_levels;
    b.AddRow({3, 3000, 1, empty_levels, empty_levels, 2});
    b.Close();

    auto [table, rgs] = ReadParquet(path);
    EXPECT_EQ(rgs, 2);
    ASSERT_EQ(table->num_rows(), 3);
    ExpectSchema(
        *table->schema(),
        {"seq_num", "timestamp", "symbol", "bid_px_0", "bid_px_1", "bid_px_2", "bid_sz_0", "bid_sz_1", "bid_sz_2",
         "ask_px_0", "ask_px_1", "ask_px_2", "ask_sz_0", "ask_sz_1", "ask_sz_2", "session"},
        {Type::UINT64, Type::UINT64, Type::STRING, Type::INT64, Type::INT64, Type::INT64, Type::UINT32, Type::UINT32,
         Type::UINT32, Type::INT64, Type::INT64, Type::INT64, Type::UINT32, Type::UINT32, Type::UINT32, Type::UINT8});

    ExpectBookL2Row(*table, 0, kDepth, 1, 1000, "AAPL", bids0, asks0, 1);
    const std::vector<PriceLevel> bids1_top3(bids1.begin(), bids1.begin() + 3);
    ExpectBookL2Row(*table, 1, kDepth, 2, 2000, "AAPL", bids1_top3, asks1, 1);
    ExpectBookL2Row(*table, 2, kDepth, 3, 3000, "SPY", empty_levels, empty_levels, 2);
}

TEST(TableBuilders, BookL2DefaultDepthWithOrderBookAndZeroDepthThrows) {
    TempDir tmp("builder_book_l2_default");
    std::vector<std::string> syms{"MSFT"};

    EXPECT_THROW(BookL2TableBuilder(syms, (tmp.path / "invalid.parquet").string(), /*depth=*/0), std::invalid_argument);
    EXPECT_TRUE(std::filesystem::is_empty(tmp.path));

    OrderBook book;
    book.Upsert(BookSide::Buy, 3100000, 100);
    book.Upsert(BookSide::Buy, 3101000, 250);
    book.Upsert(BookSide::Sell, 3102000, 300);

    const auto path = tmp.path / "book_l2_default.parquet";
    BookL2TableBuilder b(syms, path.string());
    EXPECT_EQ(b.Depth(), 10u);
    b.AddRow({42, 9999, 0, book.TopBids(b.Depth()), book.TopAsks(b.Depth()), 1});
    b.Close();

    auto [table, rgs] = ReadParquet(path);
    EXPECT_EQ(rgs, 1);
    ASSERT_EQ(table->num_rows(), 1);
    ASSERT_EQ(table->num_columns(), 44);
    ExpectBookL2Row(*table, 0, 10, 42, 9999, "MSFT", book.TopBids(10), book.TopAsks(10), 1);
}

TEST(TableBuilders, DoubleCloseIsIdempotentAcrossAllBuilders) {
    TempDir tmp("builders_double_close");
    const std::vector<std::string> syms{"AAPL"};

    {
        const auto path = tmp.path / "quotes.parquet";
        QuoteUpdateTableBuilder b(syms, path.string(), /*flush_threshold=*/4);
        b.AddRow({1000, 0, 100, 1502500, 1502600, 200, 0x00, 0x52});
        EXPECT_NO_THROW(b.Close());
        EXPECT_NO_THROW(b.Close());
        auto [table, rgs] = ReadParquet(path);
        EXPECT_EQ(rgs, 1);
        ASSERT_EQ(table->num_rows(), 1);
        ExpectQuoteRow(*table, 0, 1000, "AAPL", 100, 1502500, 1502600, 200, 0x00, 0x52);
    }

    auto verify_trade = [&]<typename BuilderT>(const std::string& filename) {
        const auto path = tmp.path / filename;
        BuilderT b(syms, path.string(), /*flush_threshold=*/4);
        b.AddRow({2000, 0, 50, 1502500, 9001, 0x80, 0x52});
        EXPECT_NO_THROW(b.Close());
        EXPECT_NO_THROW(b.Close());
        auto [table, rgs] = ReadParquet(path);
        EXPECT_EQ(rgs, 1);
        ASSERT_EQ(table->num_rows(), 1);
        ExpectTradeRow(*table, 0, 2000, "AAPL", 50, 1502500, 9001, 0x80, 0x52);
    };
    verify_trade.template operator()<TradeReportTableBuilder>("trades.parquet");
    verify_trade.template operator()<TradeBreakTableBuilder>("breaks.parquet");

    {
        const auto path = tmp.path / "official.parquet";
        OfficialPriceTableBuilder b(syms, path.string(), /*flush_threshold=*/4);
        b.AddRow({3000, 0, 0x51, 2005000, 0x52});
        EXPECT_NO_THROW(b.Close());
        EXPECT_NO_THROW(b.Close());
        auto [table, rgs] = ReadParquet(path);
        EXPECT_EQ(rgs, 1);
        ASSERT_EQ(table->num_rows(), 1);
        ExpectOfficialRow(*table, 0, 3000, "AAPL", 0x51, 2005000, 0x52);
    }

    {
        const auto path = tmp.path / "price_level_updates.parquet";
        PriceLevelUpdateTableBuilder b(syms, path.string(), /*flush_threshold=*/4);
        b.AddRow({7, 4000, 0, BookSide::Sell, 1503000, 100, 0x01, 1});
        EXPECT_NO_THROW(b.Close());
        EXPECT_NO_THROW(b.Close());
        auto [table, rgs] = ReadParquet(path);
        EXPECT_EQ(rgs, 1);
        ASSERT_EQ(table->num_rows(), 1);
        ExpectPriceLevelRow(*table, 0, 7, 4000, "AAPL", 1, 1503000, 100, 0x01, 1);
    }

    {
        const auto path = tmp.path / "book_l2.parquet";
        BookL2TableBuilder b(syms, path.string(), /*depth=*/2, /*flush_threshold=*/4);
        const std::vector<PriceLevel> bids = {{1502500, 200}};
        const std::vector<PriceLevel> asks = {{1503000, 100}};
        b.AddRow({8, 5000, 0, bids, asks, 1});
        EXPECT_NO_THROW(b.Close());
        EXPECT_NO_THROW(b.Close());
        auto [table, rgs] = ReadParquet(path);
        EXPECT_EQ(rgs, 1);
        ASSERT_EQ(table->num_rows(), 1);
        ExpectBookL2Row(*table, 0, 2, 8, 5000, "AAPL", bids, asks, 1);
    }
}

TEST(TableBuilders, ExactFlushThresholdBoundaries) {
    constexpr size_t kThreshold = 3;
    const std::vector<std::string> syms{"SPY"};

    auto verify = [&]<typename BuilderT>(const std::string& name, auto make_row) {
        TempDir tmp("builder_threshold_" + name);
        for (size_t count : {kThreshold, kThreshold + 1}) {
            const auto path = tmp.path / (name + "_" + std::to_string(count) + ".parquet");
            BuilderT b(syms, path.string(), kThreshold);
            for (size_t i = 0; i < count; ++i) {
                b.AddRow(make_row(i));
            }
            b.Close();
            auto [table, rgs] = ReadParquet(path);
            EXPECT_EQ(rgs, count == kThreshold ? 1 : 2) << name << " count=" << count;
            ASSERT_EQ(table->num_rows(), static_cast<int64_t>(count)) << name << " count=" << count;
            for (size_t i = 0; i < count; ++i) {
                EXPECT_EQ(ColumnAs<arrow::UInt64Array>(*table, "timestamp")->Value(static_cast<int64_t>(i)), 1000 + i);
            }
        }
    };

    verify.template operator()<QuoteUpdateTableBuilder>(
        "quotes", [](size_t i) { return QuoteUpdate{1000 + i, 0, 100, 1500000, 1500100, 200, 0x00, 0x52}; });
    verify.template operator()<TradeReportTableBuilder>("trades", [](size_t i) {
        return TradeReport{1000 + i, 0, 50, 1500000, static_cast<int64_t>(9000 + i), 0x00, 0x52};
    });
    verify.template operator()<TradeBreakTableBuilder>("breaks", [](size_t i) {
        return TradeBreak{1000 + i, 0, 50, 1500000, static_cast<int64_t>(9000 + i), 0x00, 0x52};
    });
    verify.template operator()<OfficialPriceTableBuilder>(
        "official", [](size_t i) { return OfficialPrice{1000 + i, 0, 0x51, 1500000, 0x52}; });
    verify.template operator()<PriceLevelUpdateTableBuilder>("price_level", [](size_t i) {
        return PriceLevelUpdate{i + 1, 1000 + i, 0, BookSide::Buy, 1500000, 100, 0x01, 1};
    });

    {
        TempDir tmp("builder_threshold_book_l2");
        const std::vector<PriceLevel> bids = {{1500000, 100}};
        const std::vector<PriceLevel> asks = {{1500100, 200}};
        for (size_t count : {kThreshold, kThreshold + 1}) {
            const auto path = tmp.path / ("book_l2_" + std::to_string(count) + ".parquet");
            BookL2TableBuilder b(syms, path.string(), /*depth=*/2, kThreshold);
            for (size_t i = 0; i < count; ++i) {
                b.AddRow({i + 1, 1000 + i, 0, bids, asks, 1});
            }
            b.Close();
            auto [table, rgs] = ReadParquet(path);
            EXPECT_EQ(rgs, count == kThreshold ? 1 : 2) << "book_l2 count=" << count;
            ASSERT_EQ(table->num_rows(), static_cast<int64_t>(count)) << "book_l2 count=" << count;
            for (size_t i = 0; i < count; ++i) {
                EXPECT_EQ(ColumnAs<arrow::UInt64Array>(*table, "timestamp")->Value(static_cast<int64_t>(i)), 1000 + i);
            }
        }
    }
}

TEST(TableBuilders, ExtremeNumericLimitsAndSymbolBoundaries) {
    TempDir tmp("builders_limits");
    const std::vector<std::string> syms{"", "ABCDEFGH"};
    constexpr uint64_t kU64Max = std::numeric_limits<uint64_t>::max();
    constexpr uint32_t kU32Max = std::numeric_limits<uint32_t>::max();
    constexpr int64_t kI64Min = std::numeric_limits<int64_t>::min();
    constexpr int64_t kI64Max = std::numeric_limits<int64_t>::max();
    constexpr uint8_t kU8Max = std::numeric_limits<uint8_t>::max();

    {
        const auto path = tmp.path / "quotes.parquet";
        QuoteUpdateTableBuilder b(syms, path.string(), /*flush_threshold=*/10);
        b.AddRow({0, 0, 0, kI64Min, 0, 0, 0, 0});
        b.AddRow({kU64Max, 1, kU32Max, kI64Max, kI64Min, kU32Max, kU8Max, kU8Max});
        b.AddRow({0, 1, 0, 0, kI64Max, 0, 0, kU8Max});
        b.Close();
        auto [table, rgs] = ReadParquet(path);
        EXPECT_EQ(rgs, 1);
        ASSERT_EQ(table->num_rows(), 3);
        ExpectQuoteRow(*table, 0, 0, "", 0, kI64Min, 0, 0, 0, 0);
        ExpectQuoteRow(*table, 1, kU64Max, "ABCDEFGH", kU32Max, kI64Max, kI64Min, kU32Max, kU8Max, kU8Max);
        ExpectQuoteRow(*table, 2, 0, "ABCDEFGH", 0, 0, kI64Max, 0, 0, kU8Max);
    }

    auto verify_trade = [&]<typename BuilderT>(const std::string& filename) {
        const auto path = tmp.path / filename;
        BuilderT b(syms, path.string(), /*flush_threshold=*/10);
        b.AddRow({0, 0, 0, kI64Min, kI64Min, 0, 0});
        b.AddRow({kU64Max, 1, kU32Max, kI64Max, kI64Max, kU8Max, kU8Max});
        b.AddRow({0, 0, 0, 0, 0, 0, 0});
        b.Close();
        auto [table, rgs] = ReadParquet(path);
        EXPECT_EQ(rgs, 1);
        ASSERT_EQ(table->num_rows(), 3);
        ExpectTradeRow(*table, 0, 0, "", 0, kI64Min, kI64Min, 0, 0);
        ExpectTradeRow(*table, 1, kU64Max, "ABCDEFGH", kU32Max, kI64Max, kI64Max, kU8Max, kU8Max);
        ExpectTradeRow(*table, 2, 0, "", 0, 0, 0, 0, 0);
    };
    verify_trade.template operator()<TradeReportTableBuilder>("trades.parquet");
    verify_trade.template operator()<TradeBreakTableBuilder>("breaks.parquet");

    {
        const auto path = tmp.path / "official.parquet";
        OfficialPriceTableBuilder b(syms, path.string(), /*flush_threshold=*/10);
        b.AddRow({0, 0, 0, kI64Min, 0});
        b.AddRow({kU64Max, 1, kU8Max, kI64Max, kU8Max});
        b.AddRow({0, 1, 0, 0, 0});
        b.Close();
        auto [table, rgs] = ReadParquet(path);
        EXPECT_EQ(rgs, 1);
        ASSERT_EQ(table->num_rows(), 3);
        ExpectOfficialRow(*table, 0, 0, "", 0, kI64Min, 0);
        ExpectOfficialRow(*table, 1, kU64Max, "ABCDEFGH", kU8Max, kI64Max, kU8Max);
        ExpectOfficialRow(*table, 2, 0, "ABCDEFGH", 0, 0, 0);
    }

    {
        const auto path = tmp.path / "price_level_updates.parquet";
        PriceLevelUpdateTableBuilder b(syms, path.string(), /*flush_threshold=*/10);
        b.AddRow({0, 0, 0, BookSide::Buy, kI64Min, 0, 0, 0});
        b.AddRow({kU64Max, kU64Max, 1, BookSide::Sell, kI64Max, kU32Max, kU8Max, kU8Max});
        b.AddRow({1, 0, 1, BookSide::Buy, 0, 0, 0, 0});
        b.Close();
        auto [table, rgs] = ReadParquet(path);
        EXPECT_EQ(rgs, 1);
        ASSERT_EQ(table->num_rows(), 3);
        ExpectPriceLevelRow(*table, 0, 0, 0, "", 0, kI64Min, 0, 0, 0);
        ExpectPriceLevelRow(*table, 1, kU64Max, kU64Max, "ABCDEFGH", 1, kI64Max, kU32Max, kU8Max, kU8Max);
        ExpectPriceLevelRow(*table, 2, 1, 0, "ABCDEFGH", 0, 0, 0, 0, 0);
    }

    {
        const auto path = tmp.path / "book_l2.parquet";
        BookL2TableBuilder b(syms, path.string(), /*depth=*/2, /*flush_threshold=*/10);
        const std::vector<PriceLevel> bids0 = {{kI64Min, 0}};
        const std::vector<PriceLevel> asks0 = {{0, 1}};
        const std::vector<PriceLevel> bids1 = {{kI64Max, kU32Max}, {kI64Min, 1}};
        const std::vector<PriceLevel> asks1 = {{kI64Min, kU32Max}, {kI64Max, kU32Max}};
        const std::vector<PriceLevel> empty_levels;
        b.AddRow({0, 0, 0, bids0, asks0, 0});
        b.AddRow({kU64Max, kU64Max, 1, bids1, asks1, kU8Max});
        b.AddRow({1, 0, 1, empty_levels, empty_levels, 0});
        b.Close();
        auto [table, rgs] = ReadParquet(path);
        EXPECT_EQ(rgs, 1);
        ASSERT_EQ(table->num_rows(), 3);
        ExpectBookL2Row(*table, 0, 2, 0, 0, "", bids0, asks0, 0);
        ExpectBookL2Row(*table, 1, 2, kU64Max, kU64Max, "ABCDEFGH", bids1, asks1, kU8Max);
        ExpectBookL2Row(*table, 2, 2, 1, 0, "ABCDEFGH", empty_levels, empty_levels, 0);
    }
}
