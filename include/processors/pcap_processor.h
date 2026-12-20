#pragma once
#include <pcap.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <ios>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>

#include "utils/endian_utils.h"
#include "utils/time_utils.h"

class PcapProcessorBase {
public:
    static constexpr size_t kEthHeaderLength = 14;
    static constexpr size_t kMinIpHeaderLength = 20;
    static constexpr size_t kUdpHeaderLength = 8;
    static constexpr size_t kMinTcpHeaderLength = 20;
    static constexpr size_t kIexHeaderLength = 40;

    struct MessageInfo {
        uint8_t version;
        uint8_t reserved;
        uint16_t message_protocol_id;
        uint32_t channel_id;
        uint32_t session_id;
        uint16_t payload_length;
        uint16_t message_count;
        uint64_t stream_offset;
        uint64_t first_message_sequence_number;
        uint64_t timestamp;
    };

    struct ParsedFrame {
        MessageInfo info;
        std::span<const std::byte> payload;
    };

    static MessageInfo ParseHeader(std::span<const std::byte> packet) {
        if (packet.size() < kIexHeaderLength) {
            throw std::out_of_range("IEX-TP header truncated");
        }
        return MessageInfo{
            .version = ReadLittleEndian<uint8_t>(packet, 0),
            .reserved = ReadLittleEndian<uint8_t>(packet, 1),
            .message_protocol_id = ReadLittleEndian<uint16_t>(packet, 2),
            .channel_id = ReadLittleEndian<uint32_t>(packet, 4),
            .session_id = ReadLittleEndian<uint32_t>(packet, 8),
            .payload_length = ReadLittleEndian<uint16_t>(packet, 12),
            .message_count = ReadLittleEndian<uint16_t>(packet, 14),
            .stream_offset = ReadLittleEndian<uint64_t>(packet, 16),
            .first_message_sequence_number = ReadLittleEndian<uint64_t>(packet, 24),
            .timestamp = ReadLittleEndian<uint64_t>(packet, 32),
        };
    }

    static std::optional<ParsedFrame> ParseFrame(std::span<const std::byte> data) {
        if (data.size() < kEthHeaderLength + kMinIpHeaderLength) return std::nullopt;

        const uint8_t first_ip_byte = std::to_integer<uint8_t>(data[kEthHeaderLength]);
        const size_t ip_header_length = static_cast<size_t>(first_ip_byte & 0x0Fu) * 4;
        if ((first_ip_byte >> 4) != 4 || ip_header_length < kMinIpHeaderLength ||
            ip_header_length > data.size() - kEthHeaderLength)
            return std::nullopt;

        const size_t transport_offset = kEthHeaderLength + ip_header_length;
        const uint8_t transport_protocol = std::to_integer<uint8_t>(data[kEthHeaderLength + 9]);
        size_t transport_header_length = 0;

        if (transport_protocol == 6) {
            if (kMinTcpHeaderLength > data.size() - transport_offset) return std::nullopt;
            const uint8_t tcp_offset_byte = std::to_integer<uint8_t>(data[transport_offset + 12]);
            transport_header_length = static_cast<size_t>(tcp_offset_byte >> 4) * 4;
            if (transport_header_length < kMinTcpHeaderLength ||
                transport_header_length > data.size() - transport_offset)
                return std::nullopt;
        } else if (transport_protocol == 17) {
            transport_header_length = kUdpHeaderLength;
            if (transport_header_length > data.size() - transport_offset) return std::nullopt;
        } else {
            return std::nullopt;
        }

        const size_t iex_offset = transport_offset + transport_header_length;
        if (kIexHeaderLength > data.size() - iex_offset) return std::nullopt;

        const MessageInfo info = ParseHeader(data.subspan(iex_offset, kIexHeaderLength));
        const size_t payload_offset = iex_offset + kIexHeaderLength;
        if (info.payload_length > data.size() - payload_offset) return std::nullopt;

        return ParsedFrame{info, data.subspan(payload_offset, info.payload_length)};
    }
};

template <typename Derived>
class PcapProcessor : public PcapProcessorBase {
public:
    explicit PcapProcessor(std::string pcap_name) : pcap_name_(std::move(pcap_name)) {}

    uint64_t DroppedPacketCount() const noexcept { return dropped_packet_count_; }

    void InitialPass() {
        char errbuf[PCAP_ERRBUF_SIZE];
        std::unique_ptr<pcap_t, decltype(&pcap_close)> handle(pcap_open_offline(pcap_name_.c_str(), errbuf),
                                                              &pcap_close);
        if (!handle) {
            throw std::ios_base::failure(errbuf);
        }

        pcap_pkthdr* header = nullptr;
        const u_char* packet_data = nullptr;
        while (pcap_next_ex(handle.get(), &header, &packet_data) == 1) {
            if (!header || !packet_data) continue;
            const size_t captured_len = std::min<size_t>(header->caplen, header->len);
            ProcessFrame({reinterpret_cast<const std::byte*>(packet_data), captured_len});
        }
        handle.reset();
        static_cast<Derived*>(this)->WriteToParquet();
    }

    void ProcessFrame(std::span<const std::byte> data) {
        const auto frame = ParseFrame(data);
        if (!frame) {
            ++dropped_packet_count_;
            return;
        }

        const std::span<const std::byte> payload = frame->payload;
        size_t offset = 0;
        for (size_t block_idx = 0; block_idx < frame->info.message_count && payload.size() - offset >= 2; ++block_idx) {
            const uint16_t message_length = ReadLittleEndian<uint16_t>(payload.subspan(offset, 2));
            const size_t block_len = size_t{2} + message_length;
            if (message_length == 0 || block_len > payload.size() - offset) break;
            static_cast<Derived*>(this)->ProcessPacket(payload.subspan(offset, block_len));
            offset += block_len;
        }
    }

    MessageInfo ProcessHeader(std::span<const std::byte> packet) const { return ParseHeader(packet); }

private:
    std::string pcap_name_;
    uint64_t dropped_packet_count_ = 0;
};
