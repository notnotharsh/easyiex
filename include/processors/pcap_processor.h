#pragma once
#include <pcap.h>

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <ios>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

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
        if (!TryFastClassicPcapPass()) {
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
        }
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
    static constexpr size_t kPcapGlobalHeaderLength = 24;
    static constexpr size_t kPcapRecordHeaderLength = 16;
    static constexpr uint32_t kPcapMaxSnaplen = 262144;
    static constexpr uint32_t kPcapLinkTypeEthernet = 1;
    static constexpr size_t kReadBufferSize = 512 * 1024;

    struct FileCloser {
        void operator()(std::FILE* fp) const noexcept {
            if (fp) std::fclose(fp);
        }
    };

    bool TryFastClassicPcapPass() {
        if (pcap_name_.empty() || pcap_name_ == "-") return false;
        std::error_code ec;
        if (!std::filesystem::is_regular_file(pcap_name_, ec) || ec) return false;

        std::unique_ptr<std::FILE, FileCloser> file(std::fopen(pcap_name_.c_str(), "rb"));
        if (!file) return false;
        std::setvbuf(file.get(), nullptr, _IONBF, 0);

        std::vector<std::byte> buf(kReadBufferSize);
        size_t pos = 0;
        size_t valid = 0;
        bool eof = false;

        auto ensure = [&](size_t need) -> bool {
            if (valid - pos >= need) return true;
            if (eof) return false;
            const size_t remaining = valid - pos;
            if (remaining > 0 && pos > 0) {
                std::memmove(buf.data(), buf.data() + pos, remaining);
            }
            pos = 0;
            valid = remaining;
            while (valid < need) {
                const size_t n = std::fread(buf.data() + valid, 1, buf.size() - valid, file.get());
                if (n == 0) {
                    eof = true;
                    return valid >= need;
                }
                valid += n;
            }
            return true;
        };

        if (!ensure(kPcapGlobalHeaderLength)) return false;

        const std::span<const std::byte> ghdr{buf.data(), kPcapGlobalHeaderLength};
        const uint32_t magic = ReadLittleEndian<uint32_t>(ghdr, 0);
        bool swapped = false;
        if (magic == 0xa1b2c3d4u || magic == 0xa1b23c4du) {
            swapped = false;
        } else if (magic == 0xd4c3b2a1u || magic == 0x4d3cb2a1u) {
            swapped = true;
        } else {
            return false;
        }

        auto maybe_swap16 = [swapped](uint16_t v) noexcept { return swapped ? std::byteswap(v) : v; };
        auto maybe_swap32 = [swapped](uint32_t v) noexcept { return swapped ? std::byteswap(v) : v; };

        const uint16_t version_major = maybe_swap16(ReadLittleEndian<uint16_t>(ghdr, 4));
        const uint16_t version_minor = maybe_swap16(ReadLittleEndian<uint16_t>(ghdr, 6));
        const uint32_t snaplen = maybe_swap32(ReadLittleEndian<uint32_t>(ghdr, 16));
        const uint32_t network = maybe_swap32(ReadLittleEndian<uint32_t>(ghdr, 20));
        if (version_major != 2 || version_minor != 4 || network != kPcapLinkTypeEthernet) {
            return false;
        }

        const uint32_t effective_snaplen = (snaplen == 0 || snaplen > kPcapMaxSnaplen) ? kPcapMaxSnaplen : snaplen;
        pos = kPcapGlobalHeaderLength;

        while (ensure(kPcapRecordHeaderLength)) {
            const std::span<const std::byte> rhdr{buf.data() + pos, kPcapRecordHeaderLength};
            const uint32_t incl_len = maybe_swap32(ReadLittleEndian<uint32_t>(rhdr, 8));
            const uint32_t orig_len = maybe_swap32(ReadLittleEndian<uint32_t>(rhdr, 12));
            pos += kPcapRecordHeaderLength;

            if (incl_len > kPcapMaxSnaplen || !ensure(incl_len)) break;

            const size_t captured_len = std::min<size_t>({incl_len, orig_len, effective_snaplen});
            ProcessFrame({buf.data() + pos, captured_len});
            pos += incl_len;
        }
        return true;
    }

    std::string pcap_name_;
    uint64_t dropped_packet_count_ = 0;
};
