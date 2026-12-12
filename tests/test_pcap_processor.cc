#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "processors/pcap_processor.h"
#include "test_parquet_helpers.h"

namespace {

class RecordingProcessor : public PcapProcessor<RecordingProcessor> {
public:
    explicit RecordingProcessor(std::string pcap_name = "") : PcapProcessor(std::move(pcap_name)) {}

    void ProcessPacket(std::span<const std::byte> block) {
        std::vector<uint8_t> copy(block.size());
        for (size_t i = 0; i < block.size(); ++i)
            copy[i] = std::to_integer<uint8_t>(block[i]);
        blocks.push_back(std::move(copy));
    }

    void WriteToParquet() { write_called = true; }

    std::vector<std::vector<uint8_t>> blocks;
    bool write_called = false;
};

std::span<const std::byte> AsBytes(const std::vector<uint8_t>& buf) {
    return {reinterpret_cast<const std::byte*>(buf.data()), buf.size()};
}

template <typename T>
void AppendLE(std::vector<uint8_t>& buf, T v) {
    for (size_t i = 0; i < sizeof(T); ++i)
        buf.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
}

std::vector<uint8_t> MakeBlock(uint8_t msg_type, uint16_t body_len, uint8_t fill = 0xAA) {
    std::vector<uint8_t> block;
    AppendLE<uint16_t>(block, body_len);
    if (body_len > 0) {
        block.push_back(msg_type);
        block.insert(block.end(), body_len - 1, fill);
    }
    return block;
}

std::vector<uint8_t> MakeIexHeader(uint16_t payload_len, uint16_t msg_count, uint64_t stream_offset = 0,
                                   uint64_t first_seq = 1, uint64_t ts = 1507200000000000000ULL) {
    std::vector<uint8_t> hdr{1, 0};
    AppendLE<uint16_t>(hdr, 0x8003);
    AppendLE<uint32_t>(hdr, 7);
    AppendLE<uint32_t>(hdr, 42);
    AppendLE<uint16_t>(hdr, payload_len);
    AppendLE<uint16_t>(hdr, msg_count);
    AppendLE<uint64_t>(hdr, stream_offset);
    AppendLE<uint64_t>(hdr, first_seq);
    AppendLE<uint64_t>(hdr, ts);
    return hdr;
}

std::vector<uint8_t> BuildFrame(uint8_t proto, const std::vector<uint8_t>& payload, uint16_t declared_len,
                                uint16_t msg_count, uint8_t ip_ihl = 0x45, size_t ip_extra = 0, uint8_t tcp_off = 0x50,
                                size_t tcp_len = 20) {
    std::vector<uint8_t> frame(14, 0x00);
    std::vector<uint8_t> ip(20 + ip_extra, 0x00);
    ip[0] = ip_ihl;
    ip[9] = proto;
    frame.insert(frame.end(), ip.begin(), ip.end());
    if (proto == 6) {
        std::vector<uint8_t> tcp(tcp_len, 0x00);
        if (tcp.size() > 12) tcp[12] = tcp_off;
        frame.insert(frame.end(), tcp.begin(), tcp.end());
    } else {
        frame.insert(frame.end(), 8, 0x00);
    }
    auto iex = MakeIexHeader(declared_len, msg_count);
    frame.insert(frame.end(), iex.begin(), iex.end());
    frame.insert(frame.end(), payload.begin(), payload.end());
    return frame;
}

struct RawPcapRecord {
    uint32_t incl_len;
    uint32_t orig_len;
    std::vector<uint8_t> bytes;
};

void WriteRawPcap(const std::filesystem::path& path, const std::vector<RawPcapRecord>& records) {
    std::vector<uint8_t> file;
    AppendLE<uint32_t>(file, 0xa1b2c3d4u);
    AppendLE<uint16_t>(file, 2);
    AppendLE<uint16_t>(file, 4);
    AppendLE<uint32_t>(file, 0);
    AppendLE<uint32_t>(file, 0);
    AppendLE<uint32_t>(file, 65535);
    AppendLE<uint32_t>(file, 1);  // LINKTYPE_ETHERNET
    for (const auto& rec : records) {
        AppendLE<uint32_t>(file, 1507200000u);
        AppendLE<uint32_t>(file, 0u);
        AppendLE<uint32_t>(file, rec.incl_len);
        AppendLE<uint32_t>(file, rec.orig_len);
        file.insert(file.end(), rec.bytes.begin(), rec.bytes.end());
    }
    std::ofstream out(path, std::ios::binary);
    ASSERT_TRUE(out.is_open());
    out.write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
}

}  // namespace

TEST(PcapProcessorHeader, ParsesValidHeaderAndRejectsTruncatedSpans) {
    RecordingProcessor proc;
    for (size_t len = 0; len < RecordingProcessor::kIexHeaderLength; ++len) {
        std::vector<uint8_t> buf(len, 0x00);
        EXPECT_THROW((void)proc.ProcessHeader(AsBytes(buf)), std::out_of_range) << "len=" << len;
    }

    auto hdr = MakeIexHeader(128, 3, 0x8000000000000012ULL, 0xFEDCBA9876543210ULL, 0x9123456789ABCDEFULL);
    hdr.push_back(0xFF);
    const auto info = proc.ProcessHeader(AsBytes(hdr));
    EXPECT_EQ(info.version, 1u);
    EXPECT_EQ(info.reserved, 0u);
    EXPECT_EQ(info.message_protocol_id, 0x8003u);
    EXPECT_EQ(info.channel_id, 7u);
    EXPECT_EQ(info.session_id, 42u);
    EXPECT_EQ(info.payload_length, 128u);
    EXPECT_EQ(info.message_count, 3u);
    EXPECT_EQ(info.stream_offset, 0x8000000000000012ULL);
    EXPECT_EQ(info.first_message_sequence_number, 0xFEDCBA9876543210ULL);
    EXPECT_EQ(info.timestamp, 0x9123456789ABCDEFULL);
}

TEST(PcapProcessorBounds, ValidatesEthernetAndIpv4Headers) {
    RecordingProcessor proc;
    const size_t min_eth_ip = RecordingProcessor::kEthHeaderLength + RecordingProcessor::kMinIpHeaderLength;
    for (size_t len = 0; len < min_eth_ip; ++len)
        proc.ProcessFrame(AsBytes(std::vector<uint8_t>(len, 0x45)));

    const auto blk = MakeBlock(0x51, 8);
    for (uint8_t ver_ihl : {uint8_t{0x00}, uint8_t{0x60}, uint8_t{0x40}, uint8_t{0x41}, uint8_t{0x44}}) {
        proc.ProcessFrame(AsBytes(BuildFrame(17, blk, static_cast<uint16_t>(blk.size()), 1, ver_ihl)));
    }
    std::vector<uint8_t> short_opts(40, 0x00);
    short_opts[14] = 0x4F;  // IHL=15 (60 bytes) > 26 remaining
    short_opts[23] = 17;
    proc.ProcessFrame(AsBytes(short_opts));

    EXPECT_TRUE(proc.blocks.empty());
    EXPECT_EQ(proc.DroppedPacketCount(), min_eth_ip + 6u);

    // Valid IPv4 with 4 bytes of options (IHL=6 -> 24 bytes).
    proc.ProcessFrame(AsBytes(BuildFrame(17, blk, static_cast<uint16_t>(blk.size()), 1, 0x46, 4)));
    ASSERT_EQ(proc.blocks.size(), 1u);
    EXPECT_EQ(proc.blocks[0], blk);
}

TEST(PcapProcessorBounds, ValidatesTransportProtocolsAndTcpDataOffset) {
    RecordingProcessor proc;
    const auto blk = MakeBlock(0x54, 10);

    for (uint8_t proto : {uint8_t{0}, uint8_t{1}, uint8_t{2}, uint8_t{255}}) {
        EXPECT_NO_THROW(proc.ProcessFrame(AsBytes(BuildFrame(proto, blk, static_cast<uint16_t>(blk.size()), 1))));
    }
    for (size_t udp_len = 0; udp_len < RecordingProcessor::kUdpHeaderLength; ++udp_len) {
        std::vector<uint8_t> f(34 + udp_len, 0x00);
        f[14] = 0x45;
        f[23] = 17;
        proc.ProcessFrame(AsBytes(f));
    }
    for (size_t tcp_len = 0; tcp_len < RecordingProcessor::kMinTcpHeaderLength; ++tcp_len) {
        std::vector<uint8_t> f(34 + tcp_len, 0x00);
        f[14] = 0x45;
        f[23] = 6;
        proc.ProcessFrame(AsBytes(f));
    }
    for (uint8_t off : {uint8_t{0x00}, uint8_t{0x40}, uint8_t{0x4F}}) {
        proc.ProcessFrame(AsBytes(BuildFrame(6, blk, static_cast<uint16_t>(blk.size()), 1, 0x45, 0, off, 20)));
    }
    std::vector<uint8_t> tcp_overflow(54, 0x00);
    tcp_overflow[14] = 0x45;
    tcp_overflow[23] = 6;
    tcp_overflow[34 + 12] = 0xF0;  // 60-byte TCP header in 20 bytes
    proc.ProcessFrame(AsBytes(tcp_overflow));

    EXPECT_TRUE(proc.blocks.empty());
    EXPECT_EQ(proc.DroppedPacketCount(), 36u);

    // Valid standard TCP (0x50) and 32-byte TCP options with reserved/NS low-nibble bits set (0x8F).
    proc.ProcessFrame(AsBytes(BuildFrame(6, blk, static_cast<uint16_t>(blk.size()), 1, 0x45, 0, 0x50, 20)));
    proc.ProcessFrame(AsBytes(BuildFrame(6, blk, static_cast<uint16_t>(blk.size()), 1, 0x45, 0, 0x8F, 32)));
    ASSERT_EQ(proc.blocks.size(), 2u);
    EXPECT_EQ(proc.blocks[0], blk);
    EXPECT_EQ(proc.blocks[1], blk);
}

TEST(PcapProcessorBounds, ValidatesIexHeaderPayloadAndBlockFraming) {
    RecordingProcessor proc;
    for (size_t iex_len = 0; iex_len < RecordingProcessor::kIexHeaderLength; ++iex_len) {
        std::vector<uint8_t> f(42 + iex_len, 0x00);
        f[14] = 0x45;
        f[23] = 17;
        proc.ProcessFrame(AsBytes(f));
    }

    const auto blk1 = MakeBlock(0x51, 6, 0x11);
    const auto blk2 = MakeBlock(0x54, 4, 0x22);
    proc.ProcessFrame(AsBytes(BuildFrame(17, blk1, static_cast<uint16_t>(blk1.size() + 1), 1)));
    proc.ProcessFrame(AsBytes(BuildFrame(17, blk1, 0xFFFF, 1)));
    EXPECT_EQ(proc.DroppedPacketCount(), 42u);

    // Valid 0-payload heartbeats (plain and padded) are not dropped.
    proc.ProcessFrame(AsBytes(BuildFrame(17, {}, 0, 0)));
    proc.ProcessFrame(AsBytes(BuildFrame(17, blk1, 0, 1)));
    EXPECT_TRUE(proc.blocks.empty());
    EXPECT_EQ(proc.DroppedPacketCount(), 42u);

    // Trailing Ethernet padding beyond payload_length must be ignored even if it resembles a block.
    std::vector<uint8_t> two_blocks = blk1;
    two_blocks.insert(two_blocks.end(), blk2.begin(), blk2.end());
    proc.ProcessFrame(AsBytes(BuildFrame(17, two_blocks, static_cast<uint16_t>(blk1.size()), 2)));
    ASSERT_EQ(proc.blocks.size(), 1u);
    EXPECT_EQ(proc.blocks[0], blk1);

    // Multi-block datagram capped by message_count=1 vs message_count>actual.
    proc.blocks.clear();
    proc.ProcessFrame(AsBytes(BuildFrame(17, two_blocks, static_cast<uint16_t>(two_blocks.size()), 1)));
    EXPECT_EQ(proc.blocks.size(), 1u);
    proc.blocks.clear();
    proc.ProcessFrame(AsBytes(BuildFrame(17, two_blocks, static_cast<uint16_t>(two_blocks.size()), 5)));
    ASSERT_EQ(proc.blocks.size(), 2u);
    EXPECT_EQ(proc.blocks[1], blk2);

    // Zero-length block, oversized block (0xFFFF), and 1-byte dangling tail stop after valid leading block.
    std::vector<uint8_t> with_zero = blk1;
    AppendLE<uint16_t>(with_zero, 0);
    std::vector<uint8_t> trunc_tail = blk1;
    AppendLE<uint16_t>(trunc_tail, 0xFFFF);
    trunc_tail.push_back(0x51);
    std::vector<uint8_t> one_byte = blk1;
    one_byte.push_back(0x05);
    for (const auto& bad_payload : {with_zero, trunc_tail, one_byte}) {
        proc.blocks.clear();
        proc.ProcessFrame(AsBytes(BuildFrame(17, bad_payload, static_cast<uint16_t>(bad_payload.size()), 3)));
        ASSERT_EQ(proc.blocks.size(), 1u);
        EXPECT_EQ(proc.blocks[0], blk1);
    }
}

TEST(PcapProcessorInitialPass, HonorsCaplenAndSkipsMalformedRecordsInPcapFile) {
    test_helpers::TempDir tmp("pcap_processor_caplen");
    RecordingProcessor missing((tmp.path / "does_not_exist.pcap").string());
    EXPECT_THROW(missing.InitialPass(), std::ios_base::failure);

    const auto valid_blk = MakeBlock(0x51, 10, 0x77);
    const auto valid_frame = BuildFrame(17, valid_blk, static_cast<uint16_t>(valid_blk.size()), 1);
    std::vector<uint8_t> snap_trunc(valid_frame.begin(), valid_frame.begin() + 50);
    auto icmp_frame = valid_frame;
    icmp_frame[23] = 1;

    const auto pcap_path = tmp.path / "mixed.pcap";
    const auto full_len = static_cast<uint32_t>(valid_frame.size());
    WriteRawPcap(pcap_path, {
                                {50u, 1500u, snap_trunc},      // caplen < orig_len (snaplen truncation)
                                {full_len, 40u, valid_frame},  // orig_len < caplen (corrupt header)
                                {full_len, full_len, icmp_frame},
                                {full_len, full_len, valid_frame},
                            });

    RecordingProcessor proc(pcap_path.string());
    ASSERT_NO_THROW(proc.InitialPass());
    EXPECT_TRUE(proc.write_called);
    EXPECT_EQ(proc.DroppedPacketCount(), 3u);
    ASSERT_EQ(proc.blocks.size(), 1u);
    EXPECT_EQ(proc.blocks[0], valid_blk);
}
