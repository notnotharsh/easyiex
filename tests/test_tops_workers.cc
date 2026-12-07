#include <gtest/gtest.h>

#include "processors/tops_workers/official_price_worker.h"
#include "processors/tops_workers/quote_update_worker.h"
#include "processors/tops_workers/trade_break_worker.h"
#include "processors/tops_workers/trade_report_worker.h"
#include "test_parquet_helpers.h"

using namespace test_helpers;

static int64_t EncodeTicker(const char* s) {
    uint64_t raw = 0;
    for (int i = 0; i < 8; ++i)
        raw |= static_cast<uint64_t>(static_cast<uint8_t>(s[i])) << (8 * i);
    return static_cast<int64_t>(raw);
}

TEST(TopsWorkers, QuoteUpdateWorkerEndToEnd) {
    TempDir tmp("worker_quotes");
    QuoteUpdateWorker w(2, (tmp.path / "quotes_").string());
    w.Process({1001, EncodeTicker("AAPL    "), 100, 1502500, 1502600, 200, 0x00, 0x52});
    w.Process({1002, EncodeTicker("BRK-B   "), 50, 3500000, 3500500, 75, 0x80, 0x4D});
    w.Close();
    EXPECT_EQ(w.Symbols(), (std::vector<std::string>{"AAPL", "BRK-B"}));
    auto [table, rgs] = ReadParquet(tmp.path / "quotes_2.parquet");
    EXPECT_EQ(rgs, 1);
    ASSERT_EQ(table->num_rows(), 2);
    ExpectQuoteRow(*table, 0, 1001, "AAPL", 100, 1502500, 1502600, 200, 0x00, 0x52);
    ExpectQuoteRow(*table, 1, 1002, "BRK-B", 50, 3500000, 3500500, 75, 0x80, 0x4D);
}

TEST(TopsWorkers, TradeReportAndBreakWorkersEndToEnd) {
    auto verify = []<typename WorkerT>(const std::string& name, int shard) {
        TempDir tmp(name);
        WorkerT w(shard, (tmp.path / "out_").string());
        w.Process({2001, EncodeTicker("SPY     "), 500, 4501000, 77001, 0x00, 0x52});
        w.Process({2002, EncodeTicker("MSFT    "), 100, 4105000, 77002, 0x80, 0x43});
        w.Close();
        EXPECT_EQ(w.Symbols(), (std::vector<std::string>{"SPY", "MSFT"}));
        auto [table, _] = ReadParquet(tmp.path / ("out_" + std::to_string(shard) + ".parquet"));
        ASSERT_EQ(table->num_rows(), 2);
        ExpectTradeRow(*table, 0, 2001, "SPY", 500, 4501000, 77001, 0x00, 0x52);
        ExpectTradeRow(*table, 1, 2002, "MSFT", 100, 4105000, 77002, 0x80, 0x43);
    };
    verify.template operator()<TradeReportWorker>("worker_trades", 1);
    verify.template operator()<TradeBreakWorker>("worker_breaks", 3);
}

TEST(TopsWorkers, OfficialPriceWorkerEndToEnd) {
    TempDir tmp("worker_official");
    OfficialPriceWorker w(0, (tmp.path / "official_").string());
    w.Process({4001, EncodeTicker("NVDA    "), 0x51, 8800000, 0x52});
    w.Process({4002, EncodeTicker("NVDA    "), 0x4D, 8850000, 0x4D});
    w.Close();
    EXPECT_EQ(w.Symbols(), (std::vector<std::string>{"NVDA"}));
    auto [table, _] = ReadParquet(tmp.path / "official_0.parquet");
    ASSERT_EQ(table->num_rows(), 2);
    ExpectOfficialRow(*table, 0, 4001, "NVDA", 0x51, 8800000, 0x52);
    ExpectOfficialRow(*table, 1, 4002, "NVDA", 0x4D, 8850000, 0x4D);
}

TEST(TopsWorkers, EmptyCloseDoesNotCreateOutputFiles) {
    TempDir tmp("worker_empty");
    const auto p = (tmp.path / "empty_").string();
    QuoteUpdateWorker(0, p).Close();
    TradeReportWorker(1, p).Close();
    TradeBreakWorker(2, p).Close();
    OfficialPriceWorker(3, p).Close();
    EXPECT_TRUE(std::filesystem::is_empty(tmp.path));
}
