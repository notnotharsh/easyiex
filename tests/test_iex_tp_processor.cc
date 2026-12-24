#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <vector>

#include "processors/iex_tp_processor.h"
#include "processors/tops_processor.h"
#include "test_parquet_helpers.h"

namespace {

struct RecordedMessage {
    uint8_t type;
    uint64_t seq_num;
    MarketSession session;
    std::vector<uint8_t> bytes;
};

class RecordingIexProcessor : public IexTpProcessor<RecordingIexProcessor> {
public:
    explicit RecordingIexProcessor(std::string pcap_name = "") : IexTpProcessor(std::move(pcap_name)) {}

    void ProcessMessage(uint8_t message_type, std::span<const std::byte> packet, uint64_t seq_num) {
        if (message_type == 0xFE) {
            RecordUnknownMessageType(message_type);
            return;
        }
        if (message_type == 0xFD && packet.size() < 10) {
            RecordTruncatedMessage();
            return;
        }
        std::vector<uint8_t> copy(packet.size());
        for (size_t i = 0; i < packet.size(); ++i)
            copy[i] = std::to_integer<uint8_t>(packet[i]);
        messages.push_back(RecordedMessage{
            .type = message_type,
            .seq_num = seq_num,
            .session = Session(),
            .bytes = std::move(copy),
        });
    }

    void WriteToParquet() {
        write_called = true;
        FlushMessageStats();
    }

    std::vector<RecordedMessage> messages;
    bool write_called = false;
};

std::span<const std::byte> AsBytes(const std::vector<uint8_t>& buf) {
    return {reinterpret_cast<const std::byte*>(buf.data()), buf.size()};
}

template <typename T>
void AppendLE(std::vector<uint8_t>& buf, T v) {
    for (size_t i = 0; i < sizeof(T); ++i)
        buf.push_back(static_cast<uint8_t>((static_cast<uint64_t>(v) >> (8 * i)) & 0xFF));
}

std::vector<uint8_t> MakeSystemEventBlock(uint8_t event_code, uint64_t ts = 1000) {
    std::vector<uint8_t> block;
    AppendLE<uint16_t>(block, 10);
    block.push_back(IexTpProcessor<RecordingIexProcessor>::kSystemEventMessageType);
    block.push_back(event_code);
    AppendLE<uint64_t>(block, ts);
    return block;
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

std::vector<uint8_t> BuildUdpFrame(const std::vector<uint8_t>& payload, uint16_t msg_count, uint64_t first_seq,
                                   uint16_t protocol_id = kTopsProtocolId) {
    std::vector<uint8_t> frame(42, 0x00);
    frame[14] = 0x45;  // IPv4 IHL=5
    frame[23] = 17;    // UDP
    frame.push_back(1);
    frame.push_back(0);
    AppendLE<uint16_t>(frame, protocol_id);
    AppendLE<uint32_t>(frame, 1);
    AppendLE<uint32_t>(frame, 1);
    AppendLE<uint16_t>(frame, static_cast<uint16_t>(payload.size()));
    AppendLE<uint16_t>(frame, msg_count);
    AppendLE<uint64_t>(frame, 0);
    AppendLE<uint64_t>(frame, first_seq);
    AppendLE<uint64_t>(frame, 1507200000000000000ULL);
    frame.insert(frame.end(), payload.begin(), payload.end());
    return frame;
}

void WriteFramesPcap(const std::filesystem::path& path, const std::vector<std::vector<uint8_t>>& frames) {
    std::vector<uint8_t> file;
    AppendLE<uint32_t>(file, 0xa1b2c3d4u);
    AppendLE<uint16_t>(file, 2);
    AppendLE<uint16_t>(file, 4);
    AppendLE<uint32_t>(file, 0);
    AppendLE<uint32_t>(file, 0);
    AppendLE<uint32_t>(file, 65535);
    AppendLE<uint32_t>(file, 1);
    for (const auto& frame : frames) {
        AppendLE<uint32_t>(file, 1507200000u);
        AppendLE<uint32_t>(file, 0u);
        AppendLE<uint32_t>(file, static_cast<uint32_t>(frame.size()));
        AppendLE<uint32_t>(file, static_cast<uint32_t>(frame.size()));
        file.insert(file.end(), frame.begin(), frame.end());
    }

    std::ofstream out(path, std::ios::binary);
    ASSERT_TRUE(out.is_open());
    out.write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
}

void WriteSingleFramePcap(const std::filesystem::path& path, const std::vector<uint8_t>& frame) {
    WriteFramesPcap(path, {frame});
}

}  // namespace

TEST(IexTpProcessorTest, AssignsMonotonicSeqNumAcrossMessagesAndSystemEvents) {
    RecordingIexProcessor proc;
    EXPECT_EQ(proc.SeqNum(), 0u);
    EXPECT_EQ(proc.Session(), MarketSession::PreMarket);
    EXPECT_EQ(proc.SessionCode(), 0u);

    const auto msg1 = MakeBlock(0x51, 8, 0x11);
    const auto msg2 = MakeBlock(0x54, 12, 0x22);
    const auto msg3 = MakeBlock(0x58, 6, 0x33);

    proc.ProcessPacket(AsBytes(MakeSystemEventBlock('R')));
    proc.ProcessPacket(AsBytes(msg1));
    proc.ProcessPacket(AsBytes(msg2));
    proc.ProcessPacket(AsBytes(MakeSystemEventBlock('M')));
    proc.ProcessPacket(AsBytes(msg3));

    EXPECT_EQ(proc.SeqNum(), 5u);
    EXPECT_EQ(proc.TruncatedMessageCount(), 0u);
    ASSERT_EQ(proc.messages.size(), 3u);

    EXPECT_EQ(proc.messages[0].type, 0x51);
    EXPECT_EQ(proc.messages[0].seq_num, 2u);
    EXPECT_EQ(proc.messages[0].session, MarketSession::Regular);
    EXPECT_EQ(proc.messages[0].bytes, msg1);

    EXPECT_EQ(proc.messages[1].type, 0x54);
    EXPECT_EQ(proc.messages[1].seq_num, 3u);
    EXPECT_EQ(proc.messages[1].session, MarketSession::Regular);
    EXPECT_EQ(proc.messages[1].bytes, msg2);

    EXPECT_EQ(proc.messages[2].type, 0x58);
    EXPECT_EQ(proc.messages[2].seq_num, 5u);
    EXPECT_EQ(proc.messages[2].session, MarketSession::PostMarket);
    EXPECT_EQ(proc.messages[2].bytes, msg3);
}

TEST(IexTpProcessorTest, TruncatedBlocksAndSystemEventsHandledSafely) {
    RecordingIexProcessor proc;
    for (size_t len = 0; len < RecordingIexProcessor::kMinBlockLength; ++len) {
        std::vector<uint8_t> short_block(len, 0x53);
        proc.ProcessPacket(AsBytes(short_block));
    }
    EXPECT_EQ(proc.TruncatedMessageCount(), 3u);
    EXPECT_EQ(proc.SeqNum(), 0u);
    EXPECT_TRUE(proc.messages.empty());

    proc.ProcessPacket(AsBytes(MakeSystemEventBlock('R')));
    EXPECT_EQ(proc.Session(), MarketSession::Regular);
    EXPECT_EQ(proc.SeqNum(), 1u);

    for (size_t total_len = RecordingIexProcessor::kMinBlockLength;
         total_len < RecordingIexProcessor::kMinSystemEventLength; ++total_len) {
        auto trunc_sys = MakeBlock(0x53, static_cast<uint16_t>(total_len - 2), 'M');
        proc.ProcessPacket(AsBytes(trunc_sys));
    }
    EXPECT_EQ(proc.TruncatedMessageCount(), 3u + 9u);
    EXPECT_EQ(proc.Session(), MarketSession::Regular);
    EXPECT_EQ(proc.SeqNum(), 10u);
    EXPECT_TRUE(proc.messages.empty());

    proc.ProcessPacket(AsBytes(MakeBlock(0x54, 10)));
    ASSERT_EQ(proc.messages.size(), 1u);
    EXPECT_EQ(proc.messages[0].seq_num, 11u);
    EXPECT_EQ(proc.messages[0].session, MarketSession::Regular);
}

TEST(IexTpProcessorTest, SessionStateTransitionsCoverAllSpecEventCodes) {
    RecordingIexProcessor proc;
    EXPECT_EQ(proc.Session(), MarketSession::PreMarket);

    proc.ProcessPacket(AsBytes(MakeSystemEventBlock('R')));
    EXPECT_EQ(proc.Session(), MarketSession::Regular);
    EXPECT_EQ(proc.SessionCode(), 1u);

    proc.ProcessPacket(AsBytes(MakeSystemEventBlock('Z')));
    EXPECT_EQ(proc.Session(), MarketSession::Regular);

    proc.ProcessPacket(AsBytes(MakeSystemEventBlock('M')));
    EXPECT_EQ(proc.Session(), MarketSession::PostMarket);
    EXPECT_EQ(proc.SessionCode(), 2u);

    proc.ProcessPacket(AsBytes(MakeSystemEventBlock('O')));
    EXPECT_EQ(proc.Session(), MarketSession::PreMarket);
    EXPECT_EQ(proc.SessionCode(), 0u);

    proc.ProcessPacket(AsBytes(MakeSystemEventBlock('E')));
    EXPECT_EQ(proc.Session(), MarketSession::PostMarket);

    proc.ProcessPacket(AsBytes(MakeSystemEventBlock('S')));
    EXPECT_EQ(proc.Session(), MarketSession::PreMarket);

    proc.ProcessPacket(AsBytes(MakeSystemEventBlock('C')));
    EXPECT_EQ(proc.Session(), MarketSession::PostMarket);

    proc.ProcessPacket(AsBytes(MakeSystemEventBlock(0xFF)));
    EXPECT_EQ(proc.Session(), MarketSession::PostMarket);
}

TEST(IexTpProcessorTest, SeqNumIsMonotonicAcrossFramesHeartbeatsAndDroppedPackets) {
    RecordingIexProcessor proc;

    std::vector<uint8_t> payload1 = MakeSystemEventBlock('R');
    const auto blk1 = MakeBlock(0x54, 8, 0x41);
    payload1.insert(payload1.end(), blk1.begin(), blk1.end());
    proc.ProcessFrame(AsBytes(BuildUdpFrame(payload1, 2, 100)));

    // Heartbeat frame (0 messages) and malformed short frame must not disturb seq_num.
    proc.ProcessFrame(AsBytes(BuildUdpFrame({}, 0, 102)));
    std::vector<uint8_t> malformed(10, 0x00);
    proc.ProcessFrame(AsBytes(malformed));

    // Second frame resets wire first_message_sequence_number back to 1; global seq_num stays monotonic.
    std::vector<uint8_t> payload2 = MakeBlock(0x51, 8, 0x42);
    const auto blk3 = MakeBlock(0x42, 8, 0x43);
    payload2.insert(payload2.end(), blk3.begin(), blk3.end());
    proc.ProcessFrame(AsBytes(BuildUdpFrame(payload2, 2, 1)));

    EXPECT_EQ(proc.DroppedPacketCount(), 1u);
    EXPECT_EQ(proc.SeqNum(), 4u);
    ASSERT_EQ(proc.messages.size(), 3u);
    EXPECT_EQ(proc.messages[0].seq_num, 2u);
    EXPECT_EQ(proc.messages[1].seq_num, 3u);
    EXPECT_EQ(proc.messages[2].seq_num, 4u);
}

TEST(IexTpProcessorTest, InitialPassReadsPcapAndFlushesMessageStats) {
    test_helpers::TempDir tmp("iex_tp_initial_pass");
    const auto pcap_path = tmp.path / "sample.pcap";

    std::vector<uint8_t> payload = MakeBlock(0x54, 10, 0x10);
    const auto unknown_blk = MakeBlock(0xFE, 4, 0x00);
    const auto trunc_blk = MakeBlock(0xFD, 4, 0x00);
    payload.insert(payload.end(), unknown_blk.begin(), unknown_blk.end());
    payload.insert(payload.end(), trunc_blk.begin(), trunc_blk.end());
    WriteSingleFramePcap(pcap_path, BuildUdpFrame(payload, 3, 1));

    RecordingIexProcessor proc(pcap_path.string());
    ::testing::internal::CaptureStdout();
    ASSERT_NO_THROW(proc.InitialPass());
    const std::string output = ::testing::internal::GetCapturedStdout();

    EXPECT_TRUE(proc.write_called);
    EXPECT_EQ(proc.SeqNum(), 3u);
    EXPECT_EQ(proc.TruncatedMessageCount(), 1u);
    ASSERT_EQ(proc.messages.size(), 1u);
    EXPECT_EQ(proc.messages[0].seq_num, 1u);
    EXPECT_NE(output.find("skipped unknown message type 0xfe: 1 message\n"), std::string::npos) << output;
    EXPECT_NE(output.find("skipped truncated messages: 1\n"), std::string::npos) << output;

    ::testing::internal::CaptureStdout();
    proc.WriteToParquet();
    const std::string second_output = ::testing::internal::GetCapturedStdout();
    EXPECT_EQ(second_output.find("0xfe"), std::string::npos) << second_output;
    EXPECT_EQ(second_output, "skipped truncated messages: 1\n");
}

TEST(IexTpProcessorTest, TopsProcessorTracksSharedSessionAndMonotonicSeqNum) {
    test_helpers::TempDir tmp("iex_tp_tops_seq");
    TopsProcessor proc("tops_seq.pcap", tmp.path.string());
    EXPECT_EQ(proc.SeqNum(), 0u);
    EXPECT_EQ(proc.Session(), MarketSession::PreMarket);

    std::vector<uint8_t> short_block(2, 0x00);
    proc.ProcessPacket(AsBytes(short_block));
    proc.ProcessPacket(AsBytes(MakeSystemEventBlock('R')));
    proc.ProcessPacket(AsBytes(MakeBlock(0x51, 42, 0x20)));
    proc.ProcessPacket(AsBytes(MakeBlock(0x54, 38, 0x20)));
    proc.ProcessPacket(AsBytes(MakeBlock(0x58, 26, 0x20)));
    proc.WriteToParquet();

    EXPECT_EQ(proc.TruncatedMessageCount(), 1u);
    EXPECT_EQ(proc.SeqNum(), 4u);
    EXPECT_EQ(proc.Session(), MarketSession::Regular);
}

TEST(IexTpProtocolIdTest, MapsProtocolIdsAndParsesFeedNames) {
    EXPECT_EQ(FeedFromProtocolId(kTopsProtocolId), IexFeed::Tops);
    EXPECT_EQ(FeedFromProtocolId(kDeepProtocolId), IexFeed::Deep);
    EXPECT_EQ(FeedFromProtocolId(0x8002), std::nullopt);
    EXPECT_EQ(FeedFromProtocolId(0x0000), std::nullopt);
    EXPECT_EQ(FeedFromProtocolId(0xFFFF), std::nullopt);

    EXPECT_EQ(ParseIexFeed("tops"), IexFeed::Tops);
    EXPECT_EQ(ParseIexFeed("deep"), IexFeed::Deep);
    EXPECT_EQ(ParseIexFeed(""), std::nullopt);
    EXPECT_EQ(ParseIexFeed("TOPS"), std::nullopt);
    EXPECT_EQ(ParseIexFeed("DEEP"), std::nullopt);
    EXPECT_EQ(ParseIexFeed("deep+"), std::nullopt);
}

TEST(IexTpProtocolIdTest, DetectsTopsAndDeepAndSkipsMalformedLeadingFrames) {
    test_helpers::TempDir tmp("iex_tp_detect_feed");

    const auto tops_pcap = tmp.path / "tops_heartbeat.pcap";
    WriteSingleFramePcap(tops_pcap, BuildUdpFrame({}, 0, 1, kTopsProtocolId));
    EXPECT_EQ(DetectIexProtocolId(tops_pcap.string()), kTopsProtocolId);
    EXPECT_EQ(DetectIexFeed(tops_pcap.string()), IexFeed::Tops);

    const auto deep_pcap = tmp.path / "deep_with_noise.pcap";
    std::vector<uint8_t> short_frame(12, 0x00);
    auto icmp_frame = BuildUdpFrame({}, 0, 1, kTopsProtocolId);
    icmp_frame[23] = 1;  // ICMP, must be skipped
    auto deep_frame = BuildUdpFrame(MakeSystemEventBlock('R'), 1, 1, kDeepProtocolId);
    WriteFramesPcap(deep_pcap, {short_frame, icmp_frame, deep_frame});

    EXPECT_EQ(DetectIexProtocolId(deep_pcap.string()), kDeepProtocolId);
    EXPECT_EQ(DetectIexFeed(deep_pcap.string()), IexFeed::Deep);
}

TEST(IexTpProtocolIdTest, RejectsUnsupportedProtocolIdEmptyPcapAndMissingFile) {
    test_helpers::TempDir tmp("iex_tp_detect_errors");

    const auto unsupported_pcap = tmp.path / "tops15.pcap";
    WriteSingleFramePcap(unsupported_pcap, BuildUdpFrame({}, 0, 1, 0x8002));
    EXPECT_EQ(DetectIexProtocolId(unsupported_pcap.string()), 0x8002u);
    try {
        (void)DetectIexFeed(unsupported_pcap.string());
        FAIL() << "expected std::runtime_error";
    } catch (const std::runtime_error& e) {
        EXPECT_NE(std::string(e.what()).find("0x8002"), std::string::npos) << e.what();
    }

    const auto empty_pcap = tmp.path / "empty.pcap";
    WriteFramesPcap(empty_pcap, {});
    EXPECT_EQ(DetectIexProtocolId(empty_pcap.string()), std::nullopt);
    EXPECT_THROW((void)DetectIexFeed(empty_pcap.string()), std::runtime_error);

    const auto missing = tmp.path / "missing.pcap";
    EXPECT_THROW((void)DetectIexProtocolId(missing.string()), std::ios_base::failure);
    EXPECT_THROW((void)DetectIexFeed(missing.string()), std::ios_base::failure);
}

TEST(IexTpProcessorTest, DispatchHelpersStampOptionalSeqNum) {
    struct CapturePool {
        std::vector<TradeReportMsg> trades;
        std::vector<TradeBreakMsg> breaks;
        std::vector<OfficialPriceMsg> officials;
        void Dispatch(int64_t, const TradeReportMsg& msg) { trades.push_back(msg); }
        void Dispatch(int64_t, const TradeBreakMsg& msg) { breaks.push_back(msg); }
        void Dispatch(int64_t, const OfficialPriceMsg& msg) { officials.push_back(msg); }
    };

    class DispatchTestProcessor : public IexTpProcessor<DispatchTestProcessor> {
    public:
        DispatchTestProcessor() : IexTpProcessor("") {}
        void ProcessMessage(uint8_t message_type, std::span<const std::byte> packet, uint64_t seq_num) {
            if (message_type == 0x54) {
                DispatchTradeMessage<TradeReportMsg>(pool, packet, seq_num);
            } else if (message_type == 0x42) {
                DispatchTradeMessage<TradeBreakMsg>(pool, packet);  // default seq_num = 0
            } else if (message_type == 0x58) {
                DispatchOfficialPrice(pool, packet, seq_num);
            } else if (message_type == 0x59) {
                DispatchOfficialPrice(pool, packet);  // default seq_num = 0
            }
        }
        void WriteToParquet() {}
        CapturePool pool;
    };

    auto make_trade = [](uint8_t type, uint8_t flags, uint64_t ts, uint32_t size, int64_t price, int64_t id) {
        std::vector<uint8_t> b;
        AppendLE<uint16_t>(b, 38);
        b.push_back(type);
        b.push_back(flags);
        AppendLE<uint64_t>(b, ts);
        const char sym[8] = {'A', 'A', 'P', 'L', ' ', ' ', ' ', ' '};
        b.insert(b.end(), sym, sym + 8);
        AppendLE<uint32_t>(b, size);
        AppendLE<int64_t>(b, price);
        AppendLE<int64_t>(b, id);
        return b;
    };
    auto make_official = [](uint8_t type, uint8_t price_type, uint64_t ts, int64_t price) {
        std::vector<uint8_t> b;
        AppendLE<uint16_t>(b, 26);
        b.push_back(type);
        b.push_back(price_type);
        AppendLE<uint64_t>(b, ts);
        const char sym[8] = {'M', 'S', 'F', 'T', ' ', ' ', ' ', ' '};
        b.insert(b.end(), sym, sym + 8);
        AppendLE<int64_t>(b, price);
        return b;
    };

    DispatchTestProcessor proc;
    proc.ProcessPacket(AsBytes(MakeSystemEventBlock('R')));
    proc.ProcessPacket(AsBytes(make_trade(0x54, 0x80, 1000, 100, 1502500, 77)));
    proc.ProcessPacket(AsBytes(make_trade(0x42, 0x40, 2000, 50, 1502500, 77)));
    proc.ProcessPacket(AsBytes(make_official(0x58, 0x51, 3000, 3100000)));
    proc.ProcessPacket(AsBytes(make_official(0x59, 0x4D, 4000, 3110000)));
    proc.ProcessPacket(AsBytes(MakeBlock(0x54, 20)));
    proc.ProcessPacket(AsBytes(MakeBlock(0x58, 12)));

    EXPECT_EQ(proc.TruncatedMessageCount(), 2u);

    ASSERT_EQ(proc.pool.trades.size(), 1u);
    EXPECT_EQ(proc.pool.trades[0].seq_num, 2u);
    EXPECT_EQ(proc.pool.trades[0].trade_id, 77);
    EXPECT_EQ(proc.pool.trades[0].session, 1u);

    ASSERT_EQ(proc.pool.breaks.size(), 1u);
    EXPECT_EQ(proc.pool.breaks[0].seq_num, 0u);
    EXPECT_EQ(proc.pool.breaks[0].size, 50u);

    ASSERT_EQ(proc.pool.officials.size(), 2u);
    EXPECT_EQ(proc.pool.officials[0].seq_num, 4u);
    EXPECT_EQ(proc.pool.officials[0].price, 3100000);
    EXPECT_EQ(proc.pool.officials[1].seq_num, 0u);
    EXPECT_EQ(proc.pool.officials[1].price, 3110000);
}
