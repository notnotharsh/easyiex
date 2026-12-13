#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

#include "processors/iex_tp_processor.h"
#include "processors/tops_workers/official_price_worker.h"
#include "processors/tops_workers/quote_update_worker.h"
#include "processors/tops_workers/trade_break_worker.h"
#include "processors/tops_workers/trade_report_worker.h"
#include "utils/worker_pool.h"

class TopsProcessor : public IexTpProcessor<TopsProcessor> {
public:
    static constexpr size_t kMinQuoteUpdateLength = 44;

    explicit TopsProcessor(std::string pcap_name, std::string output_root = "output");
    void WriteToParquet();

private:
    friend class IexTpProcessor<TopsProcessor>;

    enum class TopsMessageType : uint8_t {
        SecurityDirectoryMessage = 0x44,
        TradingStatusMessage = 0x48,
        RetailLiquidityIndicatorMessage = 0x49,
        OperationalHaltStatusMessage = 0x4f,
        ShortSalePriceTestStatusMessage = 0x50,
        QuoteUpdateMessage = 0x51,
        TradeReportMessage = 0x54,
        OfficialPriceMessage = 0x58,
        TradeBreakMessage = 0x42,
        AuctionInformationMessage = 0x41
    };

    std::string output_dir_;
    WorkerPool<QuoteUpdateWorker, QuoteUpdateMsg> quote_pool_;
    WorkerPool<TradeReportWorker, TradeReportMsg> trade_pool_;
    WorkerPool<TradeBreakWorker, TradeBreakMsg> break_pool_;
    WorkerPool<OfficialPriceWorker, OfficialPriceMsg> official_pool_;

    static std::string SetupOutputDir(const std::string& pcap_name, const std::string& output_root);
    void WriteShardMap() const;
    void ProcessMessage(uint8_t message_type, std::span<const std::byte> packet, uint64_t seq_num);
    void ProcessQuoteUpdateMessage(std::span<const std::byte> packet);
    void ProcessTradeReportMessage(std::span<const std::byte> packet);
    void ProcessTradeBreakMessage(std::span<const std::byte> packet);
    void ProcessOfficialPriceMessage(std::span<const std::byte> packet);
};
