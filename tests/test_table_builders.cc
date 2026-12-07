#include <gtest/gtest.h>

#include "persistence/official_price_table_builder.h"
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
