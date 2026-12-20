#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

#include "processors/iex_tp_processor.h"
#include "processors/tops_workers/official_price_worker.h"
#include "processors/tops_workers/trade_break_worker.h"
#include "processors/tops_workers/trade_report_worker.h"
#include "utils/worker_pool.h"

class DeepProcessor : public IexTpProcessor<DeepProcessor> {
public:
    explicit DeepProcessor(std::string pcap_name, std::string output_root = "output");
    void WriteToParquet();

private:
    friend class IexTpProcessor<DeepProcessor>;

    enum class DeepMessageType : uint8_t {
        SecurityDirectoryMessage = 0x44,
        TradingStatusMessage = 0x48,
        RetailLiquidityIndicatorMessage = 0x49,
        OperationalHaltStatusMessage = 0x4f,
        ShortSalePriceTestStatusMessage = 0x50,
        SecurityEventMessage = 0x45,
        PriceLevelUpdateBuyMessage = 0x38,
        PriceLevelUpdateSellMessage = 0x35,
        TradeReportMessage = 0x54,
        OfficialPriceMessage = 0x58,
        TradeBreakMessage = 0x42,
        AuctionInformationMessage = 0x41
    };

    std::string output_dir_;
    WorkerPool<TradeReportWorker, TradeReportMsg> trade_pool_;
    WorkerPool<TradeBreakWorker, TradeBreakMsg> break_pool_;
    WorkerPool<OfficialPriceWorker, OfficialPriceMsg> official_pool_;

    void ProcessMessage(uint8_t message_type, std::span<const std::byte> packet, uint64_t seq_num);
};
