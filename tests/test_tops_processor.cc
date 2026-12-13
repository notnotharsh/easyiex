#include <arrow/api.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "processors/pcap_processor.h"
#include "processors/tops_processor.h"
#include "test_parquet_helpers.h"

namespace {

namespace fs = std::filesystem;

constexpr uint8_t kSessionPreMarket = 0;
constexpr uint8_t kSessionRegular = 1;
constexpr uint8_t kSessionPostMarket = 2;

template <typename T>
void AppendLE(std::vector<std::byte>& buf, T v) {
    for (size_t i = 0; i < sizeof(T); ++i) {
        buf.push_back(static_cast<std::byte>((static_cast<uint64_t>(v) >> (8 * i)) & 0xFF));
    }
}

void AppendSymbol(std::vector<std::byte>& buf, std::string_view sym) {
    for (size_t i = 0; i < 8; ++i) {
        buf.push_back(static_cast<std::byte>(i < sym.size() ? sym[i] : ' '));
    }
}

std::vector<std::byte> MakeSystemEventBlock(uint8_t event_code, uint64_t ts = 1000) {
    std::vector<std::byte> block;
    AppendLE<uint16_t>(block, 10);
    block.push_back(std::byte{0x53});  // 'S'
    block.push_back(static_cast<std::byte>(event_code));
    AppendLE<uint64_t>(block, ts);
    return block;
}

std::vector<std::byte> MakeQuoteBlock(uint64_t ts, std::string_view sym, uint8_t flags = 0x00) {
    std::vector<std::byte> block;
    AppendLE<uint16_t>(block, 42);
    block.push_back(std::byte{0x51});  // 'Q'
    block.push_back(static_cast<std::byte>(flags));
    AppendLE<uint64_t>(block, ts);
    AppendSymbol(block, sym);
    AppendLE<uint32_t>(block, 100);
    AppendLE<uint64_t>(block, 1502500);
    AppendLE<uint64_t>(block, 1502600);
    AppendLE<uint32_t>(block, 200);
    return block;
}

std::vector<std::byte> MakeGenericBlock(uint8_t msg_type, uint16_t body_len = 10) {
    std::vector<std::byte> block;
    AppendLE<uint16_t>(block, body_len);
    block.push_back(static_cast<std::byte>(msg_type));
    block.resize(size_t{2} + body_len, std::byte{0x00});
    return block;
}

std::vector<fs::path> ListParquetFiles(const fs::path& dir) {
    std::vector<fs::path> files;
    for (const auto& entry : fs::directory_iterator(dir)) {
        if (entry.path().extension() == ".parquet") files.push_back(entry.path());
    }
    std::sort(files.begin(), files.end());
    return files;
}

void ExpectNoParquetFiles(const fs::path& out_dir) {
    for (const char* subdir : {"quotes", "trades", "breaks", "official_prices"}) {
        ASSERT_TRUE(fs::exists(out_dir / subdir));
        EXPECT_TRUE(ListParquetFiles(out_dir / subdir).empty()) << subdir;
    }
}

struct HeaderOnlyProcessor : public PcapProcessor<HeaderOnlyProcessor> {
    HeaderOnlyProcessor() : PcapProcessor("") {}
    void ProcessPacket(std::span<const std::byte>) {}
    void WriteToParquet() {}
};

void ExpectHeaderEq(const HeaderOnlyProcessor::MessageInfo& actual, const HeaderOnlyProcessor::MessageInfo& expected) {
    EXPECT_EQ(actual.version, expected.version);
    EXPECT_EQ(actual.reserved, expected.reserved);
    EXPECT_EQ(actual.message_protocol_id, expected.message_protocol_id);
    EXPECT_EQ(actual.channel_id, expected.channel_id);
    EXPECT_EQ(actual.session_id, expected.session_id);
    EXPECT_EQ(actual.payload_length, expected.payload_length);
    EXPECT_EQ(actual.message_count, expected.message_count);
    EXPECT_EQ(actual.stream_offset, expected.stream_offset);
    EXPECT_EQ(actual.first_message_sequence_number, expected.first_message_sequence_number);
    EXPECT_EQ(actual.timestamp, expected.timestamp);
}

class TopsProcessorUnitTest : public ::testing::Test {
protected:
    void SetUp() override {
        orig_cwd_ = fs::current_path();
        const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        tmp_dir_.emplace("tops_unit_" + std::string(info->name()));
        fs::current_path(tmp_dir_->path);
    }

    void TearDown() override {
        std::error_code ec;
        fs::current_path(orig_cwd_, ec);
        tmp_dir_.reset();
    }

    fs::path orig_cwd_;
    std::optional<test_helpers::TempDir> tmp_dir_;
};

}  // namespace

TEST(PcapProcessorHeaderTest, DecodesAllTenIexTpHeaderFields) {
    std::vector<std::byte> header;
    AppendLE<uint8_t>(header, 0x01);                     // version
    AppendLE<uint8_t>(header, 0xAB);                     // reserved
    AppendLE<uint16_t>(header, 0x8003);                  // message_protocol_id (TOPS 1.6)
    AppendLE<uint32_t>(header, 0x11223344u);             // channel_id
    AppendLE<uint32_t>(header, 0x55667788u);             // session_id
    AppendLE<uint16_t>(header, 0x03E8u);                 // payload_length (1000)
    AppendLE<uint16_t>(header, 0x002Au);                 // message_count (42)
    AppendLE<uint64_t>(header, 0x0102030405060708ull);   // stream_offset
    AppendLE<uint64_t>(header, 0x1112131415161718ull);   // first_message_sequence_number
    AppendLE<uint64_t>(header, 1507200000123456789ull);  // timestamp
    ASSERT_EQ(header.size(), 40u);

    HeaderOnlyProcessor proc;
    ExpectHeaderEq(proc.ProcessHeader(header), {.version = 0x01u,
                                                .reserved = 0xABu,
                                                .message_protocol_id = 0x8003u,
                                                .channel_id = 0x11223344u,
                                                .session_id = 0x55667788u,
                                                .payload_length = 0x03E8u,
                                                .message_count = 0x002Au,
                                                .stream_offset = 0x0102030405060708ull,
                                                .first_message_sequence_number = 0x1112131415161718ull,
                                                .timestamp = 1507200000123456789ull});

    std::array<std::byte, 40> zeros{};
    ExpectHeaderEq(proc.ProcessHeader(zeros), {});
}

TEST_F(TopsProcessorUnitTest, SessionStateTransitionsAndUnknownEventCodes) {
    TopsProcessor proc("session_transitions.pcap");

    proc.ProcessPacket(MakeQuoteBlock(1, "AAPL"));  // default PreMarket
    proc.ProcessPacket(MakeSystemEventBlock('R'));  // -> Regular
    proc.ProcessPacket(MakeQuoteBlock(2, "AAPL"));
    proc.ProcessPacket(MakeSystemEventBlock('Z'));  // unknown: stays Regular
    proc.ProcessPacket(MakeQuoteBlock(3, "AAPL"));
    proc.ProcessPacket(MakeSystemEventBlock('M'));  // Regular -> PostMarket
    proc.ProcessPacket(MakeQuoteBlock(4, "AAPL"));
    proc.ProcessPacket(MakeSystemEventBlock('S'));  // PostMarket -> PreMarket
    proc.ProcessPacket(MakeQuoteBlock(5, "AAPL"));
    proc.ProcessPacket(MakeSystemEventBlock('R'));
    proc.ProcessPacket(MakeSystemEventBlock('E'));  // Regular -> PostMarket
    proc.ProcessPacket(MakeQuoteBlock(6, "AAPL"));
    proc.ProcessPacket(MakeSystemEventBlock('R'));
    proc.ProcessPacket(MakeSystemEventBlock('C'));  // Regular -> PostMarket
    proc.ProcessPacket(MakeQuoteBlock(7, "AAPL"));
    proc.ProcessPacket(MakeSystemEventBlock(0xFF));  // unknown: stays PostMarket
    proc.ProcessPacket(MakeQuoteBlock(8, "AAPL"));
    proc.ProcessPacket(MakeSystemEventBlock('O'));  // PostMarket -> PreMarket
    proc.ProcessPacket(MakeQuoteBlock(9, "AAPL"));
    proc.ProcessPacket(MakeSystemEventBlock('R'));  // PreMarket -> Regular
    proc.ProcessPacket(MakeQuoteBlock(10, "AAPL"));
    proc.ProcessPacket(MakeSystemEventBlock('O'));  // Regular -> PreMarket
    proc.ProcessPacket(MakeQuoteBlock(11, "AAPL"));

    proc.WriteToParquet();

    const auto files = ListParquetFiles(tmp_dir_->path / "output" / "session_transitions" / "quotes");
    ASSERT_EQ(files.size(), 1u);
    auto [table, rgs] = test_helpers::ReadParquet(files[0]);
    EXPECT_EQ(rgs, 1);
    ASSERT_EQ(table->num_rows(), 11);

    const std::array<uint8_t, 11> expected_sessions = {
        kSessionPreMarket, kSessionRegular,    kSessionRegular,    kSessionPostMarket,
        kSessionPreMarket, kSessionPostMarket, kSessionPostMarket, kSessionPostMarket,
        kSessionPreMarket, kSessionRegular,    kSessionPreMarket,
    };
    auto ts_col = test_helpers::ColumnAs<arrow::UInt64Array>(*table, "timestamp");
    auto session_col = test_helpers::ColumnAs<arrow::UInt8Array>(*table, "session");
    for (int64_t i = 0; i < table->num_rows(); ++i) {
        EXPECT_EQ(ts_col->Value(i), static_cast<uint64_t>(i + 1));
        EXPECT_EQ(session_col->Value(i), expected_sessions[static_cast<size_t>(i)]) << "row " << i;
    }
}

TEST_F(TopsProcessorUnitTest, SkippedSpinMessageTypesProduceZeroRowsAndNoUnknownCounts) {
    TopsProcessor proc("skipped_spins.pcap");
    for (uint8_t type : std::array<uint8_t, 6>{'D', 'H', 'I', 'O', 'P', 'A'}) {
        proc.ProcessPacket(MakeGenericBlock(type, 32));
    }

    ::testing::internal::CaptureStdout();
    proc.WriteToParquet();
    EXPECT_TRUE(::testing::internal::GetCapturedStdout().empty());
    ExpectNoParquetFiles(tmp_dir_->path / "output" / "skipped_spins");
}

TEST_F(TopsProcessorUnitTest, UnknownTypesAggregatedAndFormattedOnWriteToParquet) {
    TopsProcessor proc("unknown_types.pcap");
    for (uint8_t type : std::array<uint8_t, 6>{0x5a, 0xff, 0xff, 0x01, 0xff, 0x01}) {
        proc.ProcessPacket(MakeGenericBlock(type));
    }

    ::testing::internal::CaptureStdout();
    proc.WriteToParquet();
    std::vector<std::string> lines;
    std::istringstream iss(::testing::internal::GetCapturedStdout());
    for (std::string line; std::getline(iss, line);)
        lines.push_back(line);
    std::sort(lines.begin(), lines.end());

    EXPECT_EQ(lines, (std::vector<std::string>{
                         "skipped unknown message type 0x1: 2 messages",
                         "skipped unknown message type 0x5a: 1 message",
                         "skipped unknown message type 0xff: 3 messages",
                     }));

    ::testing::internal::CaptureStdout();
    proc.WriteToParquet();
    EXPECT_TRUE(::testing::internal::GetCapturedStdout().empty());
    ExpectNoParquetFiles(tmp_dir_->path / "output" / "unknown_types");
}
