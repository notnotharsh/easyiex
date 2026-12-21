#include "processors/deep_processor.h"

#include "utils/endian_utils.h"

DeepProcessor::DeepProcessor(std::string pcap_name, std::string output_root, DeepOptions options)
    : IexTpProcessor(pcap_name),
      output_dir_(
          options.write_deltas
              ? SetupOutputDirs(pcap_name, output_root, {"trades", "breaks", "official_prices", "price_level_updates"})
              : SetupOutputDirs(pcap_name, output_root, {"trades", "breaks", "official_prices"})),
      trade_pool_(output_dir_ + "/trades/trades_"),
      break_pool_(output_dir_ + "/breaks/breaks_"),
      official_pool_(output_dir_ + "/official_prices/official_prices_") {
    if (options.write_deltas) {
        price_level_pool_.emplace(output_dir_ + "/price_level_updates/price_level_updates_");
    }
}

std::optional<PriceLevelUpdateMsg> DeepProcessor::DecodePriceLevelUpdate(std::span<const std::byte> packet,
                                                                         uint64_t seq_num, uint8_t session) noexcept {
    if (packet.size() < kMinPriceLevelUpdateLength) {
        return std::nullopt;
    }

    BookSide side;
    switch (static_cast<DeepMessageType>(ReadLittleEndian<uint8_t>(packet, 2))) {
        case DeepMessageType::PriceLevelUpdateBuyMessage:
            side = BookSide::Buy;
            break;
        case DeepMessageType::PriceLevelUpdateSellMessage:
            side = BookSide::Sell;
            break;
        default:
            return std::nullopt;
    }

    return PriceLevelUpdateMsg{
        .seq_num = seq_num,
        .timestamp = ReadLittleEndian<uint64_t>(packet, 4),
        .raw_symbol = ReadLittleEndian<int64_t>(packet, 12),
        .price = ReadLittleEndian<int64_t>(packet, 24),
        .size = ReadLittleEndian<uint32_t>(packet, 20),
        .side = side,
        .event_flags = ReadLittleEndian<uint8_t>(packet, 3),
        .session = session,
    };
}

void DeepProcessor::ProcessMessage(uint8_t message_type, std::span<const std::byte> packet, uint64_t seq_num) {
    switch (static_cast<DeepMessageType>(message_type)) {
        case DeepMessageType::SecurityDirectoryMessage:
        case DeepMessageType::TradingStatusMessage:
        case DeepMessageType::RetailLiquidityIndicatorMessage:
        case DeepMessageType::OperationalHaltStatusMessage:
        case DeepMessageType::ShortSalePriceTestStatusMessage:
        case DeepMessageType::SecurityEventMessage:
        case DeepMessageType::AuctionInformationMessage:
            break;
        case DeepMessageType::PriceLevelUpdateBuyMessage:
        case DeepMessageType::PriceLevelUpdateSellMessage:
            ProcessPriceLevelUpdate(packet, seq_num);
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

void DeepProcessor::ProcessPriceLevelUpdate(std::span<const std::byte> packet, uint64_t seq_num) {
    const auto update = DecodePriceLevelUpdate(packet, seq_num, SessionCode());
    if (!update) {
        RecordTruncatedMessage();
        return;
    }
    ++price_level_update_count_;
    if (price_level_pool_) {
        price_level_pool_->Dispatch(update->raw_symbol, *update);
    }
    if (price_level_handler_) {
        price_level_handler_(*update);
    }
}

void DeepProcessor::WriteToParquet() {
    trade_pool_.Close();
    break_pool_.Close();
    official_pool_.Close();
    if (price_level_pool_) {
        price_level_pool_->Close();
        WriteShardMapFile(output_dir_, ShardMapTable{"trades", trade_pool_}, ShardMapTable{"breaks", break_pool_},
                          ShardMapTable{"official_prices", official_pool_},
                          ShardMapTable{"price_level_updates", *price_level_pool_});
    } else {
        WriteShardMapFile(output_dir_, ShardMapTable{"trades", trade_pool_}, ShardMapTable{"breaks", break_pool_},
                          ShardMapTable{"official_prices", official_pool_});
    }
    FlushMessageStats();
}
