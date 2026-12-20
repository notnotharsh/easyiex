#pragma once

#include <cstddef>
#include <cstdint>
#include <format>
#include <iostream>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "processors/pcap_processor.h"
#include "utils/endian_utils.h"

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
