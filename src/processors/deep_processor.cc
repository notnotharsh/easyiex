#include "processors/deep_processor.h"

DeepProcessor::DeepProcessor(std::string pcap_name, std::string output_root)
    : IexTpProcessor(pcap_name),
      output_dir_(SetupOutputDirs(pcap_name, output_root, {"trades", "breaks", "official_prices"})),
      trade_pool_(output_dir_ + "/trades/trades_"),
      break_pool_(output_dir_ + "/breaks/breaks_"),
      official_pool_(output_dir_ + "/official_prices/official_prices_") {}

void DeepProcessor::ProcessMessage(uint8_t message_type, std::span<const std::byte> packet, uint64_t /*seq_num*/) {
    switch (static_cast<DeepMessageType>(message_type)) {
        case DeepMessageType::SecurityDirectoryMessage:
        case DeepMessageType::TradingStatusMessage:
        case DeepMessageType::RetailLiquidityIndicatorMessage:
        case DeepMessageType::OperationalHaltStatusMessage:
        case DeepMessageType::ShortSalePriceTestStatusMessage:
        case DeepMessageType::SecurityEventMessage:
        case DeepMessageType::PriceLevelUpdateBuyMessage:
        case DeepMessageType::PriceLevelUpdateSellMessage:
        case DeepMessageType::AuctionInformationMessage:
            break;
        case DeepMessageType::TradeReportMessage:
            DispatchTradeMessage<TradeReportMsg>(trade_pool_, packet);
            break;
        case DeepMessageType::OfficialPriceMessage:
            DispatchOfficialPrice(official_pool_, packet);
            break;
        case DeepMessageType::TradeBreakMessage:
            DispatchTradeMessage<TradeBreakMsg>(break_pool_, packet);
            break;
        default:
            RecordUnknownMessageType(message_type);
    }
}

void DeepProcessor::WriteToParquet() {
    trade_pool_.Close();
    break_pool_.Close();
    official_pool_.Close();
    WriteShardMapFile(output_dir_, ShardMapTable{"trades", trade_pool_}, ShardMapTable{"breaks", break_pool_},
                      ShardMapTable{"official_prices", official_pool_});
    FlushMessageStats();
}
