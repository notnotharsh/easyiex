#include "processors/tops_processor.h"

#include "utils/endian_utils.h"

TopsProcessor::TopsProcessor(std::string pcap_name, std::string output_root)
    : IexTpProcessor(pcap_name),
      output_dir_(SetupOutputDirs(pcap_name, output_root, {"quotes", "trades", "breaks", "official_prices"})),
      quote_pool_(output_dir_ + "/quotes/quotes_"),
      trade_pool_(output_dir_ + "/trades/trades_"),
      break_pool_(output_dir_ + "/breaks/breaks_"),
      official_pool_(output_dir_ + "/official_prices/official_prices_") {}

void TopsProcessor::ProcessMessage(uint8_t message_type, std::span<const std::byte> packet, uint64_t /*seq_num*/) {
    switch (static_cast<TopsMessageType>(message_type)) {
        case TopsMessageType::SecurityDirectoryMessage:
        case TopsMessageType::TradingStatusMessage:
        case TopsMessageType::RetailLiquidityIndicatorMessage:
        case TopsMessageType::OperationalHaltStatusMessage:
        case TopsMessageType::ShortSalePriceTestStatusMessage:
        case TopsMessageType::AuctionInformationMessage:
            break;
        case TopsMessageType::QuoteUpdateMessage:
            ProcessQuoteUpdateMessage(packet);
            break;
        case TopsMessageType::TradeReportMessage:
            DispatchTradeMessage<TradeReportMsg>(trade_pool_, packet);
            break;
        case TopsMessageType::OfficialPriceMessage:
            DispatchOfficialPrice(official_pool_, packet);
            break;
        case TopsMessageType::TradeBreakMessage:
            DispatchTradeMessage<TradeBreakMsg>(break_pool_, packet);
            break;
        default:
            RecordUnknownMessageType(message_type);
    }
}

void TopsProcessor::ProcessQuoteUpdateMessage(std::span<const std::byte> packet) {
    if (packet.size() < kMinQuoteUpdateLength) {
        RecordTruncatedMessage();
        return;
    }
    const int64_t raw_symbol = ReadLittleEndian<int64_t>(packet, 12);
    quote_pool_.Dispatch(raw_symbol, QuoteUpdateMsg{
                                         .timestamp = ReadLittleEndian<uint64_t>(packet, 4),
                                         .raw_symbol = raw_symbol,
                                         .bid_size = ReadLittleEndian<uint32_t>(packet, 20),
                                         .bid_price = ReadLittleEndian<int64_t>(packet, 24),
                                         .ask_price = ReadLittleEndian<int64_t>(packet, 32),
                                         .ask_size = ReadLittleEndian<uint32_t>(packet, 40),
                                         .flags = ReadLittleEndian<uint8_t>(packet, 3),
                                         .session = SessionCode(),
                                     });
}

void TopsProcessor::WriteToParquet() {
    quote_pool_.Close();
    trade_pool_.Close();
    break_pool_.Close();
    official_pool_.Close();
    WriteShardMapFile(output_dir_, ShardMapTable{"quotes", quote_pool_}, ShardMapTable{"trades", trade_pool_},
                      ShardMapTable{"breaks", break_pool_}, ShardMapTable{"official_prices", official_pool_});
    FlushMessageStats();
}
