#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <string>
#include <vector>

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
}
