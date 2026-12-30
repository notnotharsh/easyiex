#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <vector>

#include "processors/deep_processor.h"
#include "test_parquet_helpers.h"
#include "utils/endian_utils.h"

namespace {

int64_t CountRows(const std::filesystem::path& dir) {
    int64_t total = 0;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        if (entry.path().extension() == ".parquet") total += test_helpers::ReadParquet(entry.path()).first->num_rows();
    }
    return total;
}

void FeedFramedPayload(DeepProcessor& processor, std::span<const std::byte> payload) {
    if (payload.size() < 2) {
        processor.ProcessPacket(payload);
        return;
    }
    for (size_t offset = 0; offset + 2 <= payload.size();) {
        const uint16_t len = ReadLittleEndian<uint16_t>(payload, offset);
        if (len == 0 || len > payload.size() - offset - 2) break;
        processor.ProcessPacket(payload.subspan(offset, size_t{2} + len));
        offset += size_t{2} + len;
    }
}

}  // namespace

TEST(DeepFuzzCorpus, ReplaysAllSeedFilesSafely) {
    namespace fs = std::filesystem;
    const fs::path corpus_dir = fs::path(EASYIEX_SOURCE_DIR) / "tests" / "fuzz" / "corpus_deep";
    ASSERT_TRUE(fs::is_directory(corpus_dir)) << corpus_dir;

    std::vector<fs::path> seeds;
    for (const auto& entry : fs::directory_iterator(corpus_dir)) {
        if (entry.is_regular_file()) seeds.push_back(entry.path());
    }
    std::sort(seeds.begin(), seeds.end());
    ASSERT_GE(seeds.size(), 12u);

    test_helpers::TempDir tmp("deep_fuzz_corpus");
    uint64_t decoded_updates = 0;
    uint64_t truncated = 0;
    {
        DeepProcessor processor("corpus_replay.pcap", tmp.path.string());
        for (const auto& seed : seeds) {
            std::ifstream in(seed, std::ios::binary | std::ios::ate);
            ASSERT_TRUE(in.is_open()) << seed;
            std::vector<std::byte> bytes(static_cast<size_t>(in.tellg()));
            in.seekg(0);
            if (!bytes.empty())
                in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
            FeedFramedPayload(processor, bytes);
        }
        ::testing::internal::CaptureStdout();
        processor.WriteToParquet();
        (void)::testing::internal::GetCapturedStdout();
        decoded_updates = processor.PriceLevelUpdateCount();
        truncated = processor.TruncatedMessageCount();
    }

    EXPECT_EQ(decoded_updates, 5u);
    EXPECT_EQ(truncated, 6u);

    const fs::path out = tmp.path / "corpus_replay";
    EXPECT_EQ(CountRows(out / "trades"), 2);
    EXPECT_EQ(CountRows(out / "breaks"), 2);
    EXPECT_EQ(CountRows(out / "official_prices"), 2);
    EXPECT_EQ(CountRows(out / "price_level_updates"), 5);
    EXPECT_GT(CountRows(out / "book_l2"), 0);
}

TEST(DeepFuzzCorpus, IgnoresTruncatedBlocksWithoutCrashing) {
    test_helpers::TempDir tmp("deep_truncated_blocks");
    auto make_short = [](uint8_t type, size_t len) {
        std::vector<std::byte> buf(len, std::byte{0});
        if (len >= 2) {
            const uint16_t body = static_cast<uint16_t>(len - 2);
            buf[0] = static_cast<std::byte>(body & 0xFF);
            buf[1] = static_cast<std::byte>((body >> 8) & 0xFF);
        }
        if (len >= 3) buf[2] = static_cast<std::byte>(type);
        return buf;
    };

    uint64_t decoded_updates = 0;
    uint64_t truncated = 0;
    {
        DeepProcessor processor("truncated.pcap", tmp.path.string());
        for (const auto& pkt : {std::vector<std::byte>{}, make_short(0x38, 1), make_short(0x35, 2),
                                make_short(0x53, 11), make_short(0x38, 31), make_short(0x35, 31), make_short(0x54, 39),
                                make_short(0x42, 39), make_short(0x58, 27)}) {
            processor.ProcessPacket(pkt);
        }
        ::testing::internal::CaptureStdout();
        processor.WriteToParquet();
        (void)::testing::internal::GetCapturedStdout();
        decoded_updates = processor.PriceLevelUpdateCount();
        truncated = processor.TruncatedMessageCount();
    }

    EXPECT_EQ(decoded_updates, 0u);
    EXPECT_EQ(truncated, 9u);

    const auto out = tmp.path / "truncated";
    EXPECT_EQ(CountRows(out / "trades"), 0);
    EXPECT_EQ(CountRows(out / "breaks"), 0);
    EXPECT_EQ(CountRows(out / "official_prices"), 0);
    EXPECT_EQ(CountRows(out / "price_level_updates"), 0);
    EXPECT_EQ(CountRows(out / "book_l2"), 0);
}
