#include "processors/tops_processor.h"
#include "utils/endian_utils.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <ostream>
#include <stdexcept>
#include <string_view>

namespace {

std::string EscapeJsonString(std::string_view input) {
    static constexpr char kHex[] = "0123456789abcdef";
    static constexpr std::string_view kEscSrc = "\"\\\b\f\n\r\t";
    static constexpr std::string_view kEscDst = "\"\\bfnrt";
    std::string out;
    out.reserve(input.size());
    for (char ch : input) {
        const auto c = static_cast<unsigned char>(ch);
        if (const size_t idx = kEscSrc.find(ch); idx != std::string_view::npos) {
            out.push_back('\\');
            out.push_back(kEscDst[idx]);
        } else if (c < 0x20 || c >= 0x7f) {
            out += "\\u00";
            out.push_back(kHex[(c >> 4) & 0x0F]);
            out.push_back(kHex[c & 0x0F]);
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

template <typename PoolT>
void WritePoolShardMap(std::ostream& out, const PoolT& pool) {
    bool first = true;
    pool.ForEachWorker([&](int shard, const auto& worker) {
        for (const auto& sym : worker.Symbols()) {
            out << (first ? "\n" : ",\n") << "    \"" << EscapeJsonString(sym) << "\": " << shard;
            first = false;
        }
    });
}

}  // namespace

std::string TopsProcessor::SetupOutputDir(const std::string& pcap_name, const std::string& output_root) {
    namespace fs = std::filesystem;
    std::string out = (fs::path(output_root) / fs::path(pcap_name).stem()).string();
    fs::create_directories(out + "/quotes");
    fs::create_directories(out + "/trades");
    fs::create_directories(out + "/breaks");
    fs::create_directories(out + "/official_prices");
    return out;
}

TopsProcessor::TopsProcessor(std::string pcap_name, std::string output_root)
    : PcapProcessor(pcap_name),
      output_dir_(SetupOutputDir(pcap_name, output_root)),
      quote_pool_(output_dir_ + "/quotes/quotes_"),
      trade_pool_(output_dir_ + "/trades/trades_"),
      break_pool_(output_dir_ + "/breaks/breaks_"),
      official_pool_(output_dir_ + "/official_prices/official_prices_") {}

void TopsProcessor::ProcessPacket(std::span<const std::byte> packet) {
    if (packet.size() < kMinBlockLength) {
        ++truncated_message_count_;
        return;
    }

    uint8_t message_byte = ReadLittleEndian<uint8_t>(packet, 2);

    if (static_cast<TopsMessageType>(message_byte) == TopsMessageType::SystemEventMessage) {
        ProcessSystemEventMessage(packet);
        return;
    }

    switch (static_cast<TopsMessageType>(message_byte)) {
        case TopsMessageType::SecurityDirectoryMessage:
            break;
        case TopsMessageType::TradingStatusMessage:
            break;
        case TopsMessageType::RetailLiquidityIndicatorMessage:
            break;
        case TopsMessageType::OperationalHaltStatusMessage:
            break;
        case TopsMessageType::ShortSalePriceTestStatusMessage:
            break;
        case TopsMessageType::QuoteUpdateMessage:
            ProcessQuoteUpdateMessage(packet);
            break;
        case TopsMessageType::TradeReportMessage:
            ProcessTradeReportMessage(packet);
            break;
        case TopsMessageType::OfficialPriceMessage:
            ProcessOfficialPriceMessage(packet);
            break;
        case TopsMessageType::TradeBreakMessage:
            ProcessTradeBreakMessage(packet);
            break;
        case TopsMessageType::AuctionInformationMessage:
            break;
        default:
            ++unknown_type_counts_[message_byte];
    }
}

void TopsProcessor::ProcessSystemEventMessage(std::span<const std::byte> packet) {
    if (packet.size() < kMinSystemEventLength) {
        ++truncated_message_count_;
        return;
    }
    uint8_t system_event = ReadLittleEndian<uint8_t>(packet, 3);
    switch (system_event) {
        case 0x4f:
            session_ = MarketSession::PreMarket;
            break;  // 'O' Start of Messages
        case 0x53:
            session_ = MarketSession::PreMarket;
            break;  // 'S' Start of System Hours
        case 0x52:
            session_ = MarketSession::Regular;
            break;  // 'R' Start of Regular Market Hours
        case 0x4d:
            session_ = MarketSession::PostMarket;
            break;  // 'M' End of Regular Market Hours
        case 0x45:
            session_ = MarketSession::PostMarket;
            break;  // 'E' End of System Hours
        case 0x43:
            session_ = MarketSession::PostMarket;
            break;  // 'C' End of Messages
    }
}

void TopsProcessor::ProcessQuoteUpdateMessage(std::span<const std::byte> packet) {
    if (packet.size() < kMinQuoteUpdateLength) {
        ++truncated_message_count_;
        return;
    }
    int64_t raw_symbol = ReadLittleEndian<int64_t>(packet, 12);
    quote_pool_.Dispatch(raw_symbol, QuoteUpdateMsg{
                                         .timestamp = ReadLittleEndian<uint64_t>(packet, 4),
                                         .raw_symbol = raw_symbol,
                                         .bid_size = ReadLittleEndian<uint32_t>(packet, 20),
                                         .bid_price = ReadLittleEndian<int64_t>(packet, 24),
                                         .ask_price = ReadLittleEndian<int64_t>(packet, 32),
                                         .ask_size = ReadLittleEndian<uint32_t>(packet, 40),
                                         .flags = ReadLittleEndian<uint8_t>(packet, 3),
                                         .session = static_cast<uint8_t>(session_),
                                     });
}

void TopsProcessor::ProcessTradeReportMessage(std::span<const std::byte> packet) {
    if (packet.size() < kMinTradeMessageLength) {
        ++truncated_message_count_;
        return;
    }
    int64_t raw_symbol = ReadLittleEndian<int64_t>(packet, 12);
    trade_pool_.Dispatch(raw_symbol, TradeReportMsg{
                                         .timestamp = ReadLittleEndian<uint64_t>(packet, 4),
                                         .raw_symbol = raw_symbol,
                                         .size = ReadLittleEndian<uint32_t>(packet, 20),
                                         .price = ReadLittleEndian<int64_t>(packet, 24),
                                         .trade_id = ReadLittleEndian<int64_t>(packet, 32),
                                         .sale_condition_flags = ReadLittleEndian<uint8_t>(packet, 3),
                                         .session = static_cast<uint8_t>(session_),
                                     });
}

void TopsProcessor::ProcessTradeBreakMessage(std::span<const std::byte> packet) {
    if (packet.size() < kMinTradeMessageLength) {
        ++truncated_message_count_;
        return;
    }
    int64_t raw_symbol = ReadLittleEndian<int64_t>(packet, 12);
    break_pool_.Dispatch(raw_symbol, TradeBreakMsg{
                                         .timestamp = ReadLittleEndian<uint64_t>(packet, 4),
                                         .raw_symbol = raw_symbol,
                                         .size = ReadLittleEndian<uint32_t>(packet, 20),
                                         .price = ReadLittleEndian<int64_t>(packet, 24),
                                         .trade_id = ReadLittleEndian<int64_t>(packet, 32),
                                         .sale_condition_flags = ReadLittleEndian<uint8_t>(packet, 3),
                                         .session = static_cast<uint8_t>(session_),
                                     });
}

void TopsProcessor::ProcessOfficialPriceMessage(std::span<const std::byte> packet) {
    if (packet.size() < kMinOfficialPriceLength) {
        ++truncated_message_count_;
        return;
    }
    int64_t raw_symbol = ReadLittleEndian<int64_t>(packet, 12);
    official_pool_.Dispatch(raw_symbol, OfficialPriceMsg{
                                            .timestamp = ReadLittleEndian<uint64_t>(packet, 4),
                                            .raw_symbol = raw_symbol,
                                            .price_type = ReadLittleEndian<uint8_t>(packet, 3),
                                            .price = ReadLittleEndian<int64_t>(packet, 20),
                                            .session = static_cast<uint8_t>(session_),
                                        });
}

void TopsProcessor::WriteShardMap() const {
    const std::string path = output_dir_ + "/shard_map.json";
    std::ofstream f(path);
    f << "{\n  \"quotes\": {";
    WritePoolShardMap(f, quote_pool_);
    f << "\n  },\n  \"trades\": {";
    WritePoolShardMap(f, trade_pool_);
    f << "\n  },\n  \"breaks\": {";
    WritePoolShardMap(f, break_pool_);
    f << "\n  },\n  \"official_prices\": {";
    WritePoolShardMap(f, official_pool_);
    f << "\n  }\n}\n";
    if (!f) throw std::runtime_error("failed to write shard map: " + path);
}

void TopsProcessor::WriteToParquet() {
    quote_pool_.Close();
    trade_pool_.Close();
    break_pool_.Close();
    official_pool_.Close();
    WriteShardMap();
    for (const auto& [type, count] : unknown_type_counts_) {
        std::cout << "skipped unknown message type 0x" << std::hex << static_cast<int>(type) << ": " << std::dec
                  << count << (count == 1 ? " message" : " messages") << '\n';
    }
    unknown_type_counts_.clear();
    if (truncated_message_count_ > 0) {
        std::cout << "skipped truncated messages: " << truncated_message_count_ << '\n';
    }
}
