#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <optional>
#include <ostream>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "processors/pcap_processor.h"
#include "utils/endian_utils.h"
#include "utils/structures.h"

enum class MarketSession : uint8_t { PreMarket = 0, Regular = 1, PostMarket = 2 };
enum class IexFeed : uint8_t { Tops, Deep };

inline constexpr uint16_t kTopsProtocolId = 0x8003;
inline constexpr uint16_t kDeepProtocolId = 0x8004;

inline std::optional<IexFeed> FeedFromProtocolId(uint16_t protocol_id) noexcept {
    if (protocol_id == kTopsProtocolId) return IexFeed::Tops;
    if (protocol_id == kDeepProtocolId) return IexFeed::Deep;
    return std::nullopt;
}

inline std::optional<IexFeed> ParseIexFeed(std::string_view feed) noexcept {
    if (feed == "tops") return IexFeed::Tops;
    if (feed == "deep") return IexFeed::Deep;
    return std::nullopt;
}

inline std::optional<uint16_t> DetectIexProtocolId(const std::string& pcap_name) {
    char errbuf[PCAP_ERRBUF_SIZE];
    std::unique_ptr<pcap_t, decltype(&pcap_close)> handle(pcap_open_offline(pcap_name.c_str(), errbuf), &pcap_close);
    if (!handle) {
        throw std::ios_base::failure(errbuf);
    }

    pcap_pkthdr* header = nullptr;
    const u_char* packet_data = nullptr;
    while (pcap_next_ex(handle.get(), &header, &packet_data) == 1) {
        if (!header || !packet_data) continue;
        const size_t captured_len = std::min<size_t>(header->caplen, header->len);
        if (const auto frame =
                PcapProcessorBase::ParseFrame({reinterpret_cast<const std::byte*>(packet_data), captured_len})) {
            return frame->info.message_protocol_id;
        }
    }
    return std::nullopt;
}

inline IexFeed DetectIexFeed(const std::string& pcap_name) {
    const auto protocol_id = DetectIexProtocolId(pcap_name);
    if (!protocol_id) {
        throw std::runtime_error("no valid IEX-TP packets found in " + pcap_name);
    }
    if (const auto feed = FeedFromProtocolId(*protocol_id)) {
        return *feed;
    }
    throw std::runtime_error(std::format("unsupported IEX-TP protocol_id: {:#06x}", *protocol_id));
}

inline std::string EscapeJsonString(std::string_view input) {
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
struct ShardMapTable {
    std::string_view name;
    const PoolT& pool;
};

template <typename PoolT>
ShardMapTable(std::string_view, const PoolT&) -> ShardMapTable<PoolT>;

template <typename WriteTablesFn>
void WriteShardMapStream(const std::string& output_dir, WriteTablesFn&& write_tables) {
    const std::string path = output_dir + "/shard_map.json";
    std::ofstream f(path);
    f << "{";
    bool first_table = true;
    auto emit_table = [&](std::string_view name, auto&& for_each_entry) {
        f << (first_table ? "\n" : ",\n") << "  \"" << name << "\": {";
        bool first_sym = true;
        for_each_entry([&](int shard, std::string_view sym) {
            f << (first_sym ? "\n" : ",\n") << "    \"" << EscapeJsonString(sym) << "\": " << shard;
            first_sym = false;
        });
        f << "\n  }";
        first_table = false;
    };
    write_tables(emit_table);
    f << "\n}\n";
    if (!f) throw std::runtime_error("failed to write shard map: " + path);
}

template <typename... Pools>
void WriteShardMapFile(const std::string& output_dir, ShardMapTable<Pools>... tables) {
    WriteShardMapStream(output_dir, [&](auto& emit_table) {
        (emit_table(tables.name,
                    [&](auto&& emit) {
                        tables.pool.ForEachWorker([&](int shard, const auto& worker) {
                            for (const auto& sym : worker.Symbols())
                                emit(shard, sym);
                        });
                    }),
         ...);
    });
}

template <typename Derived>
class IexTpProcessor : public PcapProcessor<Derived> {
public:
    static constexpr size_t kMinBlockLength = 3;
    static constexpr size_t kMinSystemEventLength = 12;
    static constexpr size_t kMinTradeMessageLength = 40;
    static constexpr size_t kMinOfficialPriceLength = 28;
    static constexpr uint8_t kSystemEventMessageType = 0x53;

    explicit IexTpProcessor(std::string pcap_name) : PcapProcessor<Derived>(std::move(pcap_name)) {}

    void ProcessPacket(std::span<const std::byte> packet) {
        if (packet.size() < kMinBlockLength) {
            RecordTruncatedMessage();
            return;
        }

        const uint8_t message_type = ReadLittleEndian<uint8_t>(packet, 2);
        const uint64_t seq_num = ++seq_num_;

        if (message_type == kSystemEventMessageType) {
            ProcessSystemEventMessage(packet);
            return;
        }

        static_cast<Derived*>(this)->ProcessMessage(message_type, packet, seq_num);
    }

    uint64_t TruncatedMessageCount() const noexcept { return truncated_message_count_; }
    uint64_t SeqNum() const noexcept { return seq_num_; }
    MarketSession Session() const noexcept { return session_; }
    uint8_t SessionCode() const noexcept { return static_cast<uint8_t>(session_); }

protected:
    static std::string SetupOutputDirs(const std::string& pcap_name, const std::string& output_root,
                                       std::initializer_list<std::string_view> subdirs) {
        namespace fs = std::filesystem;
        const fs::path out = fs::path(output_root) / fs::path(pcap_name).stem();
        for (std::string_view sub : subdirs) {
            fs::create_directories(out / sub);
        }
        return out.string();
    }

    template <typename MsgT, typename PoolT>
    void DispatchTradeMessage(PoolT& pool, std::span<const std::byte> packet, uint64_t seq_num = 0) {
        if (packet.size() < kMinTradeMessageLength) {
            RecordTruncatedMessage();
            return;
        }
        const int64_t raw_symbol = ReadLittleEndian<int64_t>(packet, 12);
        pool.Dispatch(raw_symbol, MsgT{
                                      .timestamp = ReadLittleEndian<uint64_t>(packet, 4),
                                      .raw_symbol = raw_symbol,
                                      .size = ReadLittleEndian<uint32_t>(packet, 20),
                                      .price = ReadLittleEndian<int64_t>(packet, 24),
                                      .trade_id = ReadLittleEndian<int64_t>(packet, 32),
                                      .sale_condition_flags = ReadLittleEndian<uint8_t>(packet, 3),
                                      .session = SessionCode(),
                                      .seq_num = seq_num,
                                  });
    }

    template <typename PoolT>
    void DispatchOfficialPrice(PoolT& pool, std::span<const std::byte> packet, uint64_t seq_num = 0) {
        if (packet.size() < kMinOfficialPriceLength) {
            RecordTruncatedMessage();
            return;
        }
        const int64_t raw_symbol = ReadLittleEndian<int64_t>(packet, 12);
        pool.Dispatch(raw_symbol, OfficialPriceMsg{
                                      .timestamp = ReadLittleEndian<uint64_t>(packet, 4),
                                      .raw_symbol = raw_symbol,
                                      .price_type = ReadLittleEndian<uint8_t>(packet, 3),
                                      .price = ReadLittleEndian<int64_t>(packet, 20),
                                      .session = SessionCode(),
                                      .seq_num = seq_num,
                                  });
    }

    void RecordTruncatedMessage() noexcept { ++truncated_message_count_; }
    void RecordUnknownMessageType(uint8_t message_type) { ++unknown_type_counts_[message_type]; }

    void FlushMessageStats() {
        for (const auto& [type, count] : unknown_type_counts_) {
            std::cout << "skipped unknown message type 0x" << std::hex << static_cast<int>(type) << ": " << std::dec
                      << count << (count == 1 ? " message" : " messages") << '\n';
        }
        unknown_type_counts_.clear();
        if (truncated_message_count_ > 0) {
            std::cout << "skipped truncated messages: " << truncated_message_count_ << '\n';
        }
    }

private:
    void ProcessSystemEventMessage(std::span<const std::byte> packet) {
        if (packet.size() < kMinSystemEventLength) {
            RecordTruncatedMessage();
            return;
        }
        switch (ReadLittleEndian<uint8_t>(packet, 3)) {
            case 0x4f:  // 'O' Start of Messages
            case 0x53:  // 'S' Start of System Hours
                session_ = MarketSession::PreMarket;
                break;
            case 0x52:  // 'R' Start of Regular Market Hours
                session_ = MarketSession::Regular;
                break;
            case 0x4d:  // 'M' End of Regular Market Hours
            case 0x45:  // 'E' End of System Hours
            case 0x43:  // 'C' End of Messages
                session_ = MarketSession::PostMarket;
                break;
        }
    }

    MarketSession session_ = MarketSession::PreMarket;
    uint64_t seq_num_ = 0;
    std::unordered_map<uint8_t, uint64_t> unknown_type_counts_;
    uint64_t truncated_message_count_ = 0;
};
