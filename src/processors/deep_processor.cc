#include "processors/deep_processor.h"

#include <filesystem>

#include "utils/endian_utils.h"

std::string DeepProcessor::SetupDeepDirs(const std::string& pcap_name, const std::string& output_root,
                                         const DeepOptions& options) {
    const std::string dir = SetupOutputDirs(pcap_name, output_root, {"trades", "breaks", "official_prices"});
    if (options.write_deltas) std::filesystem::create_directories(std::filesystem::path(dir) / "price_level_updates");
    if (options.book_depth > 0) std::filesystem::create_directories(std::filesystem::path(dir) / "book_l2");
    return dir;
}

DeepProcessor::DeepProcessor(std::string pcap_name, std::string output_root, DeepOptions options)
    : IexTpProcessor(pcap_name),
      options_(options),
      output_dir_(SetupDeepDirs(pcap_name, output_root, options_)),
      shard_pool_(output_dir_, WorkerPool<DeepShardWorker, DeepMsg>::DefaultWorkerCount(), options_) {}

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
            DispatchTradeMessage<TradeReportMsg>(shard_pool_, packet, seq_num);
            break;
        case DeepMessageType::OfficialPriceMessage:
            DispatchOfficialPrice(shard_pool_, packet, seq_num);
            break;
        case DeepMessageType::TradeBreakMessage:
            DispatchTradeMessage<TradeBreakMsg>(shard_pool_, packet, seq_num);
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
    if (options_.write_deltas || options_.book_depth > 0) {
        shard_pool_.Dispatch(update->raw_symbol, *update);
    }
    if (price_level_handler_) {
        price_level_handler_(*update);
    }
}

void DeepProcessor::WriteToParquet() {
    shard_pool_.Close();
    WriteShardMapStream(output_dir_, [&](auto& emit_table) {
        auto write_deep = [&](std::string_view name, DeepTable table) {
            emit_table(name, [&](auto&& emit) {
                shard_pool_.ForEachWorker([&](int shard, const DeepShardWorker& worker) {
                    for (const auto& sym : worker.Symbols(table))
                        emit(shard, sym);
                });
            });
        };
        write_deep("trades", DeepTable::Trades);
        write_deep("breaks", DeepTable::Breaks);
        write_deep("official_prices", DeepTable::OfficialPrices);
        if (options_.write_deltas) write_deep("price_level_updates", DeepTable::PriceLevelUpdates);
        if (options_.book_depth > 0) write_deep("book_l2", DeepTable::BookL2);
    });
    FlushMessageStats();
}
