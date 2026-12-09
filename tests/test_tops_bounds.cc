#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

#include "processors/tops_processor.h"
#include "test_parquet_helpers.h"

namespace {

std::span<const std::byte> AsBytes(const std::vector<uint8_t>& buf) {
    return {reinterpret_cast<const std::byte*>(buf.data()), buf.size()};
}

std::vector<uint8_t> MakeBlock(uint8_t msg_type, size_t body_len, uint8_t b3 = 0x20, uint8_t fill = 0x20) {
    std::vector<uint8_t> block{static_cast<uint8_t>(body_len & 0xFF), static_cast<uint8_t>((body_len >> 8) & 0xFF)};
    if (body_len > 0) {
        block.push_back(msg_type);
        block.insert(block.end(), body_len - 1, fill);
        if (body_len > 1) block[3] = b3;
    }
    return block;
}

int64_t CountParquetRows(const std::filesystem::path& dir) {
    int64_t total = 0;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        if (entry.path().extension() == ".parquet") {
            total += test_helpers::ReadParquet(entry.path()).first->num_rows();
        }
    }
    return total;
}

uint8_t FirstRowSession(const std::filesystem::path& dir) {
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        if (entry.path().extension() != ".parquet") continue;
        auto [table, _] = test_helpers::ReadParquet(entry.path());
        if (table->num_rows() > 0) return test_helpers::ColumnAs<arrow::UInt8Array>(*table, "session")->Value(0);
    }
    return 0xFF;
}

struct ScopedCwd {
    std::filesystem::path orig = std::filesystem::current_path();
    explicit ScopedCwd(const std::filesystem::path& target) { std::filesystem::current_path(target); }
    ~ScopedCwd() {
        std::error_code ec;
        std::filesystem::current_path(orig, ec);
    }
};

}  // namespace

TEST(TopsProcessorBounds, TruncatedBlocksAndMessagesAreDroppedAndCounted) {
    test_helpers::TempDir tmp("tops_bounds_trunc");
    ScopedCwd cwd(tmp.path);
    TopsProcessor proc("truncated_cases.pcap");

    for (size_t n = 0; n < TopsProcessor::kMinBlockLength; ++n) {
        std::vector<uint8_t> short_block(n, 0x00);
        proc.ProcessPacket(AsBytes(short_block));
    }

    // Each parsed TOPS message type 1 byte shorter than its spec minimum.
    proc.ProcessPacket(AsBytes(MakeBlock(0x53, 9, 0x52, 0x00)));   // SystemEvent 'R': 11 < 12
    proc.ProcessPacket(AsBytes(MakeBlock(0x51, 41, 0x00, 0x00)));  // QuoteUpdate: 43 < 44
    proc.ProcessPacket(AsBytes(MakeBlock(0x54, 37, 0x00, 0x00)));  // TradeReport: 39 < 40
    proc.ProcessPacket(AsBytes(MakeBlock(0x42, 37, 0x00, 0x00)));  // TradeBreak:  39 < 40
    proc.ProcessPacket(AsBytes(MakeBlock(0x58, 25, 0x00, 0x00)));  // OfficialPrice: 27 < 28

    // Valid quote after truncated SystemEvent must still carry PreMarket session (0).
    proc.ProcessPacket(AsBytes(MakeBlock(0x51, 42)));
    proc.WriteToParquet();

    EXPECT_EQ(proc.TruncatedMessageCount(), 8u);
    const auto out_dir = tmp.path / "output" / "truncated_cases";
    EXPECT_EQ(CountParquetRows(out_dir / "quotes"), 1);
    EXPECT_EQ(FirstRowSession(out_dir / "quotes"), 0u);
    EXPECT_EQ(CountParquetRows(out_dir / "trades"), 0);
    EXPECT_EQ(CountParquetRows(out_dir / "breaks"), 0);
    EXPECT_EQ(CountParquetRows(out_dir / "official_prices"), 0);
}

TEST(TopsProcessorBounds, ExactMinimumAndGrownMessagesAreAccepted) {
    test_helpers::TempDir tmp("tops_bounds_valid");
    ScopedCwd cwd(tmp.path);

    auto run_valid = [&](const std::string& name, size_t extra) {
        TopsProcessor proc(name + ".pcap");
        proc.ProcessPacket(AsBytes(MakeBlock(0x53, 10 + extra, 0x52)));  // SystemEvent 'R'
        proc.ProcessPacket(AsBytes(MakeBlock(0x51, 42 + extra, 0x00)));  // QuoteUpdate
        proc.ProcessPacket(AsBytes(MakeBlock(0x54, 38 + extra, 0x00)));  // TradeReport
        proc.ProcessPacket(AsBytes(MakeBlock(0x42, 38 + extra, 0x00)));  // TradeBreak
        proc.ProcessPacket(AsBytes(MakeBlock(0x58, 26 + extra, 0x51)));  // OfficialPrice
        proc.WriteToParquet();

        EXPECT_EQ(proc.TruncatedMessageCount(), 0u);
        const auto out_dir = tmp.path / "output" / name;
        EXPECT_EQ(CountParquetRows(out_dir / "quotes"), 1);
        EXPECT_EQ(FirstRowSession(out_dir / "quotes"), 1u);
        EXPECT_EQ(CountParquetRows(out_dir / "trades"), 1);
        EXPECT_EQ(CountParquetRows(out_dir / "breaks"), 1);
        EXPECT_EQ(CountParquetRows(out_dir / "official_prices"), 1);
    };

    run_valid("exact_min_cases", 0);
    run_valid("grown_cases", 6);
}
