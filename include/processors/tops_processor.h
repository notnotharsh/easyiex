#pragma once
#include <cstddef>
#include <cstdint>
#include <unordered_map>

#include "processors/pcap_processor.h"
#include "processors/tops_workers/official_price_worker.h"
#include "processors/tops_workers/quote_update_worker.h"
#include "processors/tops_workers/trade_break_worker.h"
#include "processors/tops_workers/trade_report_worker.h"
#include "utils/worker_pool.h"

class TopsProcessor : public PcapProcessor<TopsProcessor> {
public:
    static constexpr size_t kMinBlockLength = 3;
    static constexpr size_t kMinSystemEventLength = 12;
    static constexpr size_t kMinQuoteUpdateLength = 44;
    static constexpr size_t kMinTradeMessageLength = 40;
    static constexpr size_t kMinOfficialPriceLength = 28;

    explicit TopsProcessor(std::string pcap_name, std::string output_root = "output");
    void ProcessPacket(std::span<const std::byte> packet);
    void WriteToParquet();
    uint64_t TruncatedMessageCount() const noexcept { return truncated_message_count_; }

private:
    enum class MarketSession : uint8_t { PreMarket = 0, Regular = 1, PostMarket = 2 };
    MarketSession session_ = MarketSession::PreMarket;
    enum class TopsMessageType : uint8_t {
        SystemEventMessage = 0x53,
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

    std::unordered_map<uint8_t, uint64_t> unknown_type_counts_;
    uint64_t truncated_message_count_ = 0;

    static std::string SetupOutputDir(const std::string& pcap_name, const std::string& output_root);
    void WriteShardMap() const;
    void ProcessSystemEventMessage(std::span<const std::byte> packet);
    void ProcessQuoteUpdateMessage(std::span<const std::byte> packet);
    void ProcessTradeReportMessage(std::span<const std::byte> packet);
    void ProcessTradeBreakMessage(std::span<const std::byte> packet);
    void ProcessOfficialPriceMessage(std::span<const std::byte> packet);
};
