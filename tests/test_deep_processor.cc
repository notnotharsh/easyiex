#include <arrow/api.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "processors/deep_processor.h"
#include "test_parquet_helpers.h"
#include "utils/endian_utils.h"

namespace {

namespace fs = std::filesystem;

constexpr uint8_t kSessionPreMarket = 0;
constexpr uint8_t kSessionRegular = 1;
constexpr uint8_t kSessionPostMarket = 2;

template <typename T>
void AppendLE(std::vector<uint8_t>& buf, T v) {
    const auto u = static_cast<std::make_unsigned_t<T>>(v);
    for (size_t i = 0; i < sizeof(T); ++i)
        buf.push_back(static_cast<uint8_t>((u >> (8 * i)) & 0xFF));
}

void AppendSymbol(std::vector<uint8_t>& buf, std::string_view sym) {
    for (size_t i = 0; i < 8; ++i)
        buf.push_back(static_cast<uint8_t>(i < sym.size() ? sym[i] : ' '));
}

std::span<const std::byte> AsBytes(const std::vector<uint8_t>& buf) {
    return {reinterpret_cast<const std::byte*>(buf.data()), buf.size()};
}

std::vector<uint8_t> WrapBlock(const std::vector<uint8_t>& body) {
    std::vector<uint8_t> block;
    AppendLE<uint16_t>(block, static_cast<uint16_t>(body.size()));
    block.insert(block.end(), body.begin(), body.end());
    return block;
}

std::vector<uint8_t> MakeSystemEventBlock(uint8_t event_code, uint64_t ts = 1000) {
    std::vector<uint8_t> body = {0x53, event_code};
    AppendLE<uint64_t>(body, ts);
    return WrapBlock(body);
}

std::vector<uint8_t> MakeTradeBlock(uint8_t type, uint8_t flags, uint64_t ts, std::string_view sym, uint32_t size,
                                    int64_t price, int64_t trade_id) {
    std::vector<uint8_t> body = {type, flags};
    AppendLE<uint64_t>(body, ts);
    AppendSymbol(body, sym);
    AppendLE<uint32_t>(body, size);
    AppendLE<int64_t>(body, price);
    AppendLE<int64_t>(body, trade_id);
    return WrapBlock(body);
}

std::vector<uint8_t> MakeOfficialPriceBlock(uint8_t price_type, uint64_t ts, std::string_view sym, int64_t price) {
    std::vector<uint8_t> body = {0x58, price_type};
    AppendLE<uint64_t>(body, ts);
    AppendSymbol(body, sym);
    AppendLE<int64_t>(body, price);
    return WrapBlock(body);
}

std::vector<uint8_t> MakePriceLevelBlock(uint8_t side_type, uint8_t event_flags, uint64_t ts, std::string_view sym,
                                         uint32_t size, int64_t price) {
    std::vector<uint8_t> body = {side_type, event_flags};
    AppendLE<uint64_t>(body, ts);
    AppendSymbol(body, sym);
    AppendLE<uint32_t>(body, size);
    AppendLE<int64_t>(body, price);
    return WrapBlock(body);
}

std::vector<uint8_t> MakeGenericBlock(uint8_t msg_type, uint16_t body_len = 10) {
    std::vector<uint8_t> body(body_len, 0x00);
    if (body_len > 0) body[0] = msg_type;
    return WrapBlock(body);
}

void WriteDeepPcap(const fs::path& path, const std::vector<std::vector<uint8_t>>& blocks) {
    std::vector<uint8_t> payload;
    for (const auto& blk : blocks)
        payload.insert(payload.end(), blk.begin(), blk.end());

    std::vector<uint8_t> frame(42, 0x00);
    frame[14] = 0x45;  // IPv4 IHL=5
    frame[23] = 17;    // UDP
    frame.push_back(1);
    frame.push_back(0);
    AppendLE<uint16_t>(frame, kDeepProtocolId);
    AppendLE<uint32_t>(frame, 1);
    AppendLE<uint32_t>(frame, 1);
    AppendLE<uint16_t>(frame, static_cast<uint16_t>(payload.size()));
    AppendLE<uint16_t>(frame, static_cast<uint16_t>(blocks.size()));
    AppendLE<uint64_t>(frame, 0);
    AppendLE<uint64_t>(frame, 1);
    AppendLE<uint64_t>(frame, 1507200000000000000ULL);
    frame.insert(frame.end(), payload.begin(), payload.end());

    std::vector<uint8_t> file;
    AppendLE<uint32_t>(file, 0xa1b2c3d4u);
    AppendLE<uint16_t>(file, 2);
    AppendLE<uint16_t>(file, 4);
    AppendLE<uint32_t>(file, 0);
    AppendLE<uint32_t>(file, 0);
    AppendLE<uint32_t>(file, 65535);
    AppendLE<uint32_t>(file, 1);
    AppendLE<uint32_t>(file, 1507200000u);
    AppendLE<uint32_t>(file, 0u);
    AppendLE<uint32_t>(file, static_cast<uint32_t>(frame.size()));
    AppendLE<uint32_t>(file, static_cast<uint32_t>(frame.size()));
    file.insert(file.end(), frame.begin(), frame.end());

    std::ofstream out(path, std::ios::binary);
    ASSERT_TRUE(out.is_open());
    out.write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
}

std::vector<fs::path> ListParquetFiles(const fs::path& dir) {
    std::vector<fs::path> files;
    for (const auto& entry : fs::directory_iterator(dir)) {
        if (entry.path().extension() == ".parquet") files.push_back(entry.path());
    }
    std::sort(files.begin(), files.end());
    return files;
}

std::shared_ptr<arrow::Table> ReadSingleShard(const fs::path& dir) {
    const auto files = ListParquetFiles(dir);
    EXPECT_EQ(files.size(), 1u) << dir;
    if (files.size() != 1u) return nullptr;
    auto [table, rgs] = test_helpers::ReadParquet(files[0]);
    EXPECT_EQ(rgs, 1) << files[0];
    return table;
}

std::string ReadFile(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    EXPECT_TRUE(in.is_open()) << path;
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

}  // namespace

TEST(DeepProcessorTest, ParsesDeepPcapWithSessionsTradesBreaksOfficialPricesAndShardMap) {
    test_helpers::TempDir tmp("deep_e2e");
    const fs::path pcap_path = tmp.path / "deep_sample.pcap";
    const fs::path out_root = tmp.path / "out";
    constexpr uint64_t kTs0 = 1507209000000000000ULL;

    const std::vector<std::vector<uint8_t>> blocks = {
        MakeSystemEventBlock('O', kTs0),
        MakeTradeBlock('T', 0x00, kTs0 + 10, "AAPL", 50, 1500000, 1001),
        MakeSystemEventBlock('R', kTs0 + 20),
        MakePriceLevelBlock('8', 0x01, kTs0 + 30, "AAPL", 200, 1502500),
        MakePriceLevelBlock('5', 0x01, kTs0 + 40, "AAPL", 300, 1503500),
        MakeTradeBlock('T', 0x80, kTs0 + 50, "AAPL", 100, 1503000, 1002),
        MakeTradeBlock('B', 0x40, kTs0 + 60, "AAPL", 100, 1503000, 1002),
        MakeOfficialPriceBlock('Q', kTs0 + 70, "AAPL", 1501000),
        MakeSystemEventBlock('M', kTs0 + 80),
        MakeTradeBlock('T', 0x01, kTs0 + 90, "AAPL", 25, 1504000, 1003),
        MakeOfficialPriceBlock('M', kTs0 + 100, "AAPL", 1504500),
    };
    WriteDeepPcap(pcap_path, blocks);

    DeepProcessor proc(pcap_path.string(), out_root.string());
    std::vector<PriceLevelUpdateMsg> decoded_updates;
    proc.SetPriceLevelHandler([&](const PriceLevelUpdateMsg& msg) { decoded_updates.push_back(msg); });
    ::testing::internal::CaptureStdout();
    ASSERT_NO_THROW(proc.InitialPass());
    EXPECT_TRUE(::testing::internal::GetCapturedStdout().empty());

    EXPECT_EQ(proc.SeqNum(), blocks.size());
    EXPECT_EQ(proc.Session(), MarketSession::PostMarket);
    EXPECT_EQ(proc.TruncatedMessageCount(), 0u);
    EXPECT_EQ(proc.DroppedPacketCount(), 0u);
    EXPECT_EQ(proc.PriceLevelUpdateCount(), 2u);
    ASSERT_EQ(decoded_updates.size(), 2u);

    EXPECT_EQ(decoded_updates[0].seq_num, 4u);
    EXPECT_EQ(decoded_updates[0].timestamp, kTs0 + 30);
    EXPECT_EQ(Int64ToTicker(decoded_updates[0].raw_symbol), "AAPL");
    EXPECT_EQ(decoded_updates[0].size, 200u);
    EXPECT_EQ(decoded_updates[0].price, 1502500);
    EXPECT_EQ(decoded_updates[0].side, BookSide::Buy);
    EXPECT_EQ(decoded_updates[0].event_flags, 0x01u);
    EXPECT_EQ(decoded_updates[0].session, kSessionRegular);

    EXPECT_EQ(decoded_updates[1].seq_num, 5u);
    EXPECT_EQ(decoded_updates[1].timestamp, kTs0 + 40);
    EXPECT_EQ(Int64ToTicker(decoded_updates[1].raw_symbol), "AAPL");
    EXPECT_EQ(decoded_updates[1].size, 300u);
    EXPECT_EQ(decoded_updates[1].price, 1503500);
    EXPECT_EQ(decoded_updates[1].side, BookSide::Sell);
    EXPECT_EQ(decoded_updates[1].event_flags, 0x01u);
    EXPECT_EQ(decoded_updates[1].session, kSessionRegular);

    const fs::path out_dir = out_root / "deep_sample";
    EXPECT_FALSE(fs::exists(out_dir / "quotes"));
    ASSERT_TRUE(fs::exists(out_dir / "trades"));
    ASSERT_TRUE(fs::exists(out_dir / "breaks"));
    ASSERT_TRUE(fs::exists(out_dir / "official_prices"));
    ASSERT_TRUE(fs::exists(out_dir / "price_level_updates"));
    ASSERT_TRUE(fs::exists(out_dir / "book_l2"));

    const auto trades = ReadSingleShard(out_dir / "trades");
    ASSERT_NE(trades, nullptr);
    test_helpers::ExpectSchema(
        *trades->schema(),
        {"seq_num", "timestamp", "symbol", "size", "price", "trade_id", "sale_condition_flags", "session"},
        {arrow::Type::UINT64, arrow::Type::UINT64, arrow::Type::STRING, arrow::Type::UINT32, arrow::Type::INT64,
         arrow::Type::INT64, arrow::Type::UINT8, arrow::Type::UINT8});
    ASSERT_EQ(trades->num_rows(), 3);
    test_helpers::ExpectDeepTradeRow(*trades, 0, 2, kTs0 + 10, "AAPL", 50, 1500000, 1001, 0x00, kSessionPreMarket);
    test_helpers::ExpectDeepTradeRow(*trades, 1, 6, kTs0 + 50, "AAPL", 100, 1503000, 1002, 0x80, kSessionRegular);
    test_helpers::ExpectDeepTradeRow(*trades, 2, 10, kTs0 + 90, "AAPL", 25, 1504000, 1003, 0x01, kSessionPostMarket);

    const auto breaks = ReadSingleShard(out_dir / "breaks");
    ASSERT_NE(breaks, nullptr);
    test_helpers::ExpectSchema(
        *breaks->schema(),
        {"seq_num", "timestamp", "symbol", "size", "price", "trade_id", "sale_condition_flags", "session"},
        {arrow::Type::UINT64, arrow::Type::UINT64, arrow::Type::STRING, arrow::Type::UINT32, arrow::Type::INT64,
         arrow::Type::INT64, arrow::Type::UINT8, arrow::Type::UINT8});
    ASSERT_EQ(breaks->num_rows(), 1);
    test_helpers::ExpectDeepTradeRow(*breaks, 0, 7, kTs0 + 60, "AAPL", 100, 1503000, 1002, 0x40, kSessionRegular);

    const auto official = ReadSingleShard(out_dir / "official_prices");
    ASSERT_NE(official, nullptr);
    test_helpers::ExpectSchema(*official->schema(),
                               {"seq_num", "timestamp", "symbol", "price_type", "price", "session"},
                               {arrow::Type::UINT64, arrow::Type::UINT64, arrow::Type::STRING, arrow::Type::UINT8,
                                arrow::Type::INT64, arrow::Type::UINT8});
    ASSERT_EQ(official->num_rows(), 2);
    test_helpers::ExpectDeepOfficialRow(*official, 0, 8, kTs0 + 70, "AAPL", 'Q', 1501000, kSessionRegular);
    test_helpers::ExpectDeepOfficialRow(*official, 1, 11, kTs0 + 100, "AAPL", 'M', 1504500, kSessionPostMarket);

    const auto deltas = ReadSingleShard(out_dir / "price_level_updates");
    ASSERT_NE(deltas, nullptr);
    test_helpers::ExpectSchema(*deltas->schema(),
                               {"seq_num", "timestamp", "symbol", "side", "price", "size", "event_flags", "session"},
                               {arrow::Type::UINT64, arrow::Type::UINT64, arrow::Type::STRING, arrow::Type::UINT8,
                                arrow::Type::INT64, arrow::Type::UINT32, arrow::Type::UINT8, arrow::Type::UINT8});
    ASSERT_EQ(deltas->num_rows(), 2);
    test_helpers::ExpectPriceLevelRow(*deltas, 0, 4, kTs0 + 30, "AAPL", 0, 1502500, 200, 0x01, kSessionRegular);
    test_helpers::ExpectPriceLevelRow(*deltas, 1, 5, kTs0 + 40, "AAPL", 1, 1503500, 300, 0x01, kSessionRegular);

    const auto book = ReadSingleShard(out_dir / "book_l2");
    ASSERT_NE(book, nullptr);
    ASSERT_EQ(book->num_columns(), 44);  // default depth 10
    ASSERT_EQ(book->num_rows(), 2);
    const std::vector<PriceLevel> expected_bids{{1502500, 200}};
    const std::vector<PriceLevel> expected_asks{{1503500, 300}};
    test_helpers::ExpectBookL2Row(*book, 0, 10, 4, kTs0 + 30, "AAPL", expected_bids, {}, kSessionRegular);
    test_helpers::ExpectBookL2Row(*book, 1, 10, 5, kTs0 + 40, "AAPL", expected_bids, expected_asks, kSessionRegular);

    const std::string shard_map = ReadFile(out_dir / "shard_map.json");
    EXPECT_EQ(shard_map.find("\"quotes\""), std::string::npos) << shard_map;
    EXPECT_NE(shard_map.find("\"trades\""), std::string::npos) << shard_map;
    EXPECT_NE(shard_map.find("\"breaks\""), std::string::npos) << shard_map;
    EXPECT_NE(shard_map.find("\"official_prices\""), std::string::npos) << shard_map;
    EXPECT_NE(shard_map.find("\"price_level_updates\""), std::string::npos) << shard_map;
    EXPECT_NE(shard_map.find("\"book_l2\""), std::string::npos) << shard_map;
    EXPECT_NE(shard_map.find("\"AAPL\""), std::string::npos) << shard_map;
}

TEST(DeepProcessorTest, WriteDeltasFalseSkipsPriceLevelUpdatesOutputAndShardMap) {
    test_helpers::TempDir tmp("deep_no_deltas");
    const fs::path pcap_path = tmp.path / "deep_no_deltas.pcap";
    const fs::path out_root = tmp.path / "out";
    constexpr uint64_t kTs0 = 1507209000000000000ULL;

    const std::vector<std::vector<uint8_t>> blocks = {
        MakeSystemEventBlock('R', kTs0),
        MakePriceLevelBlock('8', 0x01, kTs0 + 10, "AAPL", 200, 1502500),
        MakePriceLevelBlock('5', 0x00, kTs0 + 20, "AAPL", 0, 1503500),
        MakeTradeBlock('T', 0x80, kTs0 + 30, "MSFT", 100, 3105000, 5001),
    };
    WriteDeepPcap(pcap_path, blocks);

    DeepProcessor proc(pcap_path.string(), out_root.string(), DeepOptions{.write_deltas = false});
    std::vector<PriceLevelUpdateMsg> decoded_updates;
    proc.SetPriceLevelHandler([&](const PriceLevelUpdateMsg& msg) { decoded_updates.push_back(msg); });
    ASSERT_NO_THROW(proc.InitialPass());

    EXPECT_EQ(proc.PriceLevelUpdateCount(), 2u);
    ASSERT_EQ(decoded_updates.size(), 2u);

    const fs::path out_dir = out_root / "deep_no_deltas";
    EXPECT_FALSE(fs::exists(out_dir / "price_level_updates"));
    const auto book = ReadSingleShard(out_dir / "book_l2");
    ASSERT_NE(book, nullptr);
    ASSERT_EQ(book->num_rows(), 1);
    const std::vector<PriceLevel> expected_bids{{1502500, 200}};
    test_helpers::ExpectBookL2Row(*book, 0, 10, 2, kTs0 + 10, "AAPL", expected_bids, {}, kSessionRegular);

    const auto trades = ReadSingleShard(out_dir / "trades");
    ASSERT_NE(trades, nullptr);
    ASSERT_EQ(trades->num_rows(), 1);
    test_helpers::ExpectDeepTradeRow(*trades, 0, 4, kTs0 + 30, "MSFT", 100, 3105000, 5001, 0x80, kSessionRegular);

    const std::string shard_map = ReadFile(out_dir / "shard_map.json");
    EXPECT_EQ(shard_map.find("\"price_level_updates\""), std::string::npos) << shard_map;
    EXPECT_NE(shard_map.find("\"book_l2\""), std::string::npos) << shard_map;
    EXPECT_NE(shard_map.find("\"trades\""), std::string::npos) << shard_map;
    EXPECT_NE(shard_map.find("\"breaks\""), std::string::npos) << shard_map;
    EXPECT_NE(shard_map.find("\"official_prices\""), std::string::npos) << shard_map;
}

TEST(DeepProcessorTest, BookDepthControlsBookL2AndZeroDisablesIt) {
    constexpr uint64_t kTs0 = 1507209000000000000ULL;
    const std::vector<std::vector<uint8_t>> blocks = {
        MakeSystemEventBlock('R', kTs0),
        MakePriceLevelBlock('8', 0x00, kTs0 + 10, "AAPL", 100, 1500000),
        MakePriceLevelBlock('8', 0x01, kTs0 + 20, "AAPL", 200, 1501000),
        MakePriceLevelBlock('8', 0x01, kTs0 + 30, "AAPL", 300, 1499000),  // below depth 2 -> deduped
        MakePriceLevelBlock('5', 0x01, kTs0 + 40, "AAPL", 150, 1502000),
        MakeTradeBlock('T', 0x00, kTs0 + 50, "MSFT", 50, 4100000, 9001),
    };

    // Custom depth = 2.
    {
        test_helpers::TempDir tmp("deep_depth_2");
        const fs::path pcap_path = tmp.path / "depth2.pcap";
        WriteDeepPcap(pcap_path, blocks);

        DeepProcessor proc(pcap_path.string(), (tmp.path / "out").string(), DeepOptions{.book_depth = 2});
        ASSERT_NO_THROW(proc.InitialPass());

        const fs::path out_dir = tmp.path / "out" / "depth2";
        const auto book = ReadSingleShard(out_dir / "book_l2");
        ASSERT_NE(book, nullptr);
        ASSERT_EQ(book->num_columns(), 12);
        ASSERT_EQ(book->num_rows(), 2);
        const std::vector<PriceLevel> bids{{1501000, 200}, {1500000, 100}};
        const std::vector<PriceLevel> asks{{1502000, 150}};
        test_helpers::ExpectBookL2Row(*book, 0, 2, 3, kTs0 + 20, "AAPL", bids, {}, kSessionRegular);
        test_helpers::ExpectBookL2Row(*book, 1, 2, 5, kTs0 + 40, "AAPL", bids, asks, kSessionRegular);

        const auto deltas = ReadSingleShard(out_dir / "price_level_updates");
        ASSERT_NE(deltas, nullptr);
        EXPECT_EQ(deltas->num_rows(), 4);
    }

    // book_depth = 0 disables book_l2 while keeping price_level_updates.
    {
        test_helpers::TempDir tmp("deep_depth_0");
        const fs::path pcap_path = tmp.path / "depth0.pcap";
        WriteDeepPcap(pcap_path, blocks);

        DeepProcessor proc(pcap_path.string(), (tmp.path / "out").string(), DeepOptions{.book_depth = 0});
        ASSERT_NO_THROW(proc.InitialPass());

        const fs::path out_dir = tmp.path / "out" / "depth0";
        EXPECT_FALSE(fs::exists(out_dir / "book_l2"));
        const auto deltas = ReadSingleShard(out_dir / "price_level_updates");
        ASSERT_NE(deltas, nullptr);
        EXPECT_EQ(deltas->num_rows(), 4);
        const std::string shard_map = ReadFile(out_dir / "shard_map.json");
        EXPECT_EQ(shard_map.find("\"book_l2\""), std::string::npos) << shard_map;
        EXPECT_NE(shard_map.find("\"price_level_updates\""), std::string::npos) << shard_map;
    }

    // Both disabled skips both L2 outputs while still firing handler/counts and writing trades.
    {
        test_helpers::TempDir tmp("deep_both_off");
        const fs::path pcap_path = tmp.path / "both_off.pcap";
        WriteDeepPcap(pcap_path, blocks);

        DeepProcessor proc(pcap_path.string(), (tmp.path / "out").string(),
                           DeepOptions{.write_deltas = false, .book_depth = 0});
        size_t handler_calls = 0;
        proc.SetPriceLevelHandler([&](const PriceLevelUpdateMsg&) { ++handler_calls; });
        ASSERT_NO_THROW(proc.InitialPass());

        EXPECT_EQ(proc.PriceLevelUpdateCount(), 4u);
        EXPECT_EQ(handler_calls, 4u);

        const fs::path out_dir = tmp.path / "out" / "both_off";
        EXPECT_FALSE(fs::exists(out_dir / "book_l2"));
        EXPECT_FALSE(fs::exists(out_dir / "price_level_updates"));
        const auto trades = ReadSingleShard(out_dir / "trades");
        ASSERT_NE(trades, nullptr);
        ASSERT_EQ(trades->num_rows(), 1);
        const std::string shard_map = ReadFile(out_dir / "shard_map.json");
        EXPECT_EQ(shard_map.find("\"book_l2\""), std::string::npos) << shard_map;
        EXPECT_EQ(shard_map.find("\"price_level_updates\""), std::string::npos) << shard_map;
    }
}

TEST(DeepProcessorTest, SkipsKnownDeepAdminTypesAndDecodesPriceLevelsWithoutUnknownCounts) {
    test_helpers::TempDir tmp("deep_skipped");
    DeepProcessor proc("deep_skipped.pcap", tmp.path.string());

    for (uint8_t type : std::array<uint8_t, 9>{'D', 'H', 'I', 'O', 'P', 'E', 'A', '8', '5'}) {
        proc.ProcessPacket(AsBytes(MakeGenericBlock(type, 32)));
    }

    ::testing::internal::CaptureStdout();
    proc.WriteToParquet();
    EXPECT_TRUE(::testing::internal::GetCapturedStdout().empty());
    EXPECT_EQ(proc.SeqNum(), 9u);
    EXPECT_EQ(proc.PriceLevelUpdateCount(), 2u);
    EXPECT_EQ(proc.TruncatedMessageCount(), 0u);

    const fs::path out_dir = tmp.path / "deep_skipped";
    for (const char* subdir : {"trades", "breaks", "official_prices", "book_l2"}) {
        EXPECT_TRUE(ListParquetFiles(out_dir / subdir).empty()) << subdir;
    }
}

TEST(DeepProcessorTest, DecodePriceLevelUpdateDecodesBuyAndSellFields) {
    const auto buy_blk = MakePriceLevelBlock('8', 0x00, 1507209000123456789ULL, "BRK.B", 1250, 4125000);
    const auto buy = DeepProcessor::DecodePriceLevelUpdate(AsBytes(buy_blk), 77, kSessionRegular);
    ASSERT_TRUE(buy.has_value());
    EXPECT_EQ(buy->seq_num, 77u);
    EXPECT_EQ(buy->timestamp, 1507209000123456789ULL);
    EXPECT_EQ(Int64ToTicker(buy->raw_symbol), "BRK.B");
    EXPECT_EQ(buy->size, 1250u);
    EXPECT_EQ(buy->price, 4125000);
    EXPECT_EQ(buy->side, BookSide::Buy);
    EXPECT_EQ(buy->event_flags, 0x00u);
    EXPECT_EQ(buy->session, kSessionRegular);

    const auto sell_delete_blk = MakePriceLevelBlock('5', 0x01, 1507209000999999999ULL, "ABCDEFGH", 0, -50000);
    const auto sell = DeepProcessor::DecodePriceLevelUpdate(AsBytes(sell_delete_blk), 78, kSessionPostMarket);
    ASSERT_TRUE(sell.has_value());
    EXPECT_EQ(sell->seq_num, 78u);
    EXPECT_EQ(sell->timestamp, 1507209000999999999ULL);
    EXPECT_EQ(Int64ToTicker(sell->raw_symbol), "ABCDEFGH");
    EXPECT_EQ(sell->size, 0u);
    EXPECT_EQ(sell->price, -50000);
    EXPECT_EQ(sell->side, BookSide::Sell);
    EXPECT_EQ(sell->event_flags, 0x01u);
    EXPECT_EQ(sell->session, kSessionPostMarket);

    auto extremes_blk = MakePriceLevelBlock('8', 0xFF, std::numeric_limits<uint64_t>::max(), "Z",
                                            std::numeric_limits<uint32_t>::max(), std::numeric_limits<int64_t>::min());
    extremes_blk.resize(extremes_blk.size() + 6, 0xAA);
    const auto extremes = DeepProcessor::DecodePriceLevelUpdate(AsBytes(extremes_blk), 99, kSessionPreMarket);
    ASSERT_TRUE(extremes.has_value());
    EXPECT_EQ(extremes->seq_num, 99u);
    EXPECT_EQ(extremes->timestamp, std::numeric_limits<uint64_t>::max());
    EXPECT_EQ(Int64ToTicker(extremes->raw_symbol), "Z");
    EXPECT_EQ(extremes->size, std::numeric_limits<uint32_t>::max());
    EXPECT_EQ(extremes->price, std::numeric_limits<int64_t>::min());
    EXPECT_EQ(extremes->side, BookSide::Buy);
    EXPECT_EQ(extremes->event_flags, 0xFFu);
    EXPECT_EQ(extremes->session, kSessionPreMarket);
}

TEST(DeepProcessorTest, DecodePriceLevelUpdateRejectsTruncatedAndWrongTypes) {
    for (uint8_t side_type : std::array<uint8_t, 2>{'8', '5'}) {
        for (size_t len = 0; len < DeepProcessor::kMinPriceLevelUpdateLength; ++len) {
            std::vector<uint8_t> buf(len, 0x00);
            if (len >= 3) buf[2] = side_type;
            EXPECT_FALSE(DeepProcessor::DecodePriceLevelUpdate(AsBytes(buf), 1, kSessionPreMarket).has_value())
                << "side_type=" << static_cast<int>(side_type) << " len=" << len;
        }
    }

    for (uint8_t wrong_type : std::array<uint8_t, 8>{'Q', 'T', 'B', 'X', 'S', 'D', 0x00, 0xFF}) {
        const auto blk = MakeGenericBlock(wrong_type, 30);
        ASSERT_EQ(blk.size(), DeepProcessor::kMinPriceLevelUpdateLength);
        EXPECT_FALSE(DeepProcessor::DecodePriceLevelUpdate(AsBytes(blk), 1, kSessionRegular).has_value())
            << "wrong_type=" << static_cast<int>(wrong_type);
    }
}

TEST(DeepProcessorTest, RecordsTopsQuoteAndUnknownTypesAndWriteToParquetIsIdempotent) {
    test_helpers::TempDir tmp("deep_unknown");
    DeepProcessor proc("deep_unknown.pcap", tmp.path.string());

    proc.ProcessPacket(AsBytes(MakeGenericBlock('Q', 42)));  // TOPS-only quote update
    proc.ProcessPacket(AsBytes(MakeGenericBlock(0xff, 8)));
    proc.ProcessPacket(AsBytes(MakeGenericBlock(0xff, 8)));

    ::testing::internal::CaptureStdout();
    proc.WriteToParquet();
    std::vector<std::string> lines;
    std::istringstream iss(::testing::internal::GetCapturedStdout());
    for (std::string line; std::getline(iss, line);)
        lines.push_back(line);
    std::sort(lines.begin(), lines.end());

    EXPECT_EQ(lines, (std::vector<std::string>{
                         "skipped unknown message type 0x51: 1 message",
                         "skipped unknown message type 0xff: 2 messages",
                     }));

    ::testing::internal::CaptureStdout();
    proc.WriteToParquet();
    EXPECT_TRUE(::testing::internal::GetCapturedStdout().empty());
}

TEST(DeepProcessorTest, HandlesTruncatedAndGrownMessagesSafely) {
    test_helpers::TempDir tmp("deep_bounds");
    DeepProcessor proc("deep_bounds.pcap", tmp.path.string());

    size_t expected_truncated = 0;
    for (size_t len = 0; len < DeepProcessor::kMinBlockLength; ++len) {
        std::vector<uint8_t> short_blk(len, 0x54);
        proc.ProcessPacket(AsBytes(short_blk));
        ++expected_truncated;
    }

    for (auto [type, min_len] : std::array<std::pair<uint8_t, size_t>, 6>{
             {{'S', DeepProcessor::kMinSystemEventLength},
              {'8', DeepProcessor::kMinPriceLevelUpdateLength},
              {'5', DeepProcessor::kMinPriceLevelUpdateLength},
              {'T', DeepProcessor::kMinTradeMessageLength},
              {'B', DeepProcessor::kMinTradeMessageLength},
              {'X', DeepProcessor::kMinOfficialPriceLength}},
         }) {
        for (size_t total_len = DeepProcessor::kMinBlockLength; total_len < min_len; ++total_len) {
            proc.ProcessPacket(AsBytes(MakeGenericBlock(type, static_cast<uint16_t>(total_len - 2))));
            ++expected_truncated;
        }
    }

    std::vector<PriceLevelUpdateMsg> decoded_updates;
    proc.SetPriceLevelHandler([&](const PriceLevelUpdateMsg& msg) { decoded_updates.push_back(msg); });

    // Exact minimum and grown messages must be accepted after truncated inputs.
    proc.ProcessPacket(AsBytes(MakeSystemEventBlock('R', 500)));
    proc.ProcessPacket(AsBytes(MakePriceLevelBlock('8', 0x00, 900, "MSFT", 500, 3102000)));
    auto grown_sell = MakePriceLevelBlock('5', 0x01, 950, "MSFT", 0, 3103000);
    grown_sell.resize(grown_sell.size() + 6, 0xCC);
    proc.ProcessPacket(AsBytes(grown_sell));
    auto grown_trade = MakeTradeBlock('T', 0x80, 1000, "MSFT", 75, 3102500, 42);
    grown_trade.resize(grown_trade.size() + 8, 0xEE);
    proc.ProcessPacket(AsBytes(grown_trade));
    proc.ProcessPacket(AsBytes(MakeTradeBlock('B', 0x00, 1100, "MSFT", 75, 3102500, 42)));
    auto grown_official = MakeOfficialPriceBlock('Q', 1200, "MSFT", 3100000);
    grown_official.resize(grown_official.size() + 4, 0xDD);
    proc.ProcessPacket(AsBytes(grown_official));

    ::testing::internal::CaptureStdout();
    proc.WriteToParquet();
    const std::string output = ::testing::internal::GetCapturedStdout();

    EXPECT_EQ(proc.TruncatedMessageCount(), expected_truncated);
    EXPECT_EQ(proc.PriceLevelUpdateCount(), 2u);
    ASSERT_EQ(decoded_updates.size(), 2u);
    EXPECT_EQ(decoded_updates[0].side, BookSide::Buy);
    EXPECT_EQ(decoded_updates[0].timestamp, 900u);
    EXPECT_EQ(decoded_updates[0].size, 500u);
    EXPECT_EQ(decoded_updates[0].price, 3102000);
    EXPECT_EQ(decoded_updates[0].event_flags, 0x00u);
    EXPECT_EQ(decoded_updates[0].session, kSessionRegular);
    EXPECT_EQ(decoded_updates[1].side, BookSide::Sell);
    EXPECT_EQ(decoded_updates[1].timestamp, 950u);
    EXPECT_EQ(decoded_updates[1].size, 0u);
    EXPECT_EQ(decoded_updates[1].price, 3103000);
    EXPECT_EQ(decoded_updates[1].event_flags, 0x01u);
    EXPECT_EQ(decoded_updates[1].session, kSessionRegular);
    EXPECT_NE(output.find("skipped truncated messages: " + std::to_string(expected_truncated)), std::string::npos)
        << output;

    const fs::path out_dir = tmp.path / "deep_bounds";
    const auto trades = ReadSingleShard(out_dir / "trades");
    ASSERT_NE(trades, nullptr);
    ASSERT_EQ(trades->num_rows(), 1);
    test_helpers::ExpectDeepTradeRow(*trades, 0, decoded_updates[1].seq_num + 1, 1000, "MSFT", 75, 3102500, 42, 0x80,
                                     kSessionRegular);

    const auto breaks = ReadSingleShard(out_dir / "breaks");
    ASSERT_NE(breaks, nullptr);
    ASSERT_EQ(breaks->num_rows(), 1);
    test_helpers::ExpectDeepTradeRow(*breaks, 0, decoded_updates[1].seq_num + 2, 1100, "MSFT", 75, 3102500, 42, 0x00,
                                     kSessionRegular);

    const auto official = ReadSingleShard(out_dir / "official_prices");
    ASSERT_NE(official, nullptr);
    ASSERT_EQ(official->num_rows(), 1);
    test_helpers::ExpectDeepOfficialRow(*official, 0, decoded_updates[1].seq_num + 3, 1200, "MSFT", 'Q', 3100000,
                                        kSessionRegular);

    const auto deltas = ReadSingleShard(out_dir / "price_level_updates");
    ASSERT_NE(deltas, nullptr);
    ASSERT_EQ(deltas->num_rows(), 2);
    test_helpers::ExpectPriceLevelRow(*deltas, 0, decoded_updates[0].seq_num, 900, "MSFT", 0, 3102000, 500, 0x00,
                                      kSessionRegular);
    test_helpers::ExpectPriceLevelRow(*deltas, 1, decoded_updates[1].seq_num, 950, "MSFT", 1, 3103000, 0, 0x01,
                                      kSessionRegular);

    const auto book = ReadSingleShard(out_dir / "book_l2");
    ASSERT_NE(book, nullptr);
    ASSERT_EQ(book->num_rows(), 1);
    const std::vector<PriceLevel> expected_bids{{3102000, 500}};
    test_helpers::ExpectBookL2Row(*book, 0, 10, decoded_updates[1].seq_num, 950, "MSFT", expected_bids, {},
                                  kSessionRegular);
}

TEST(DeepProcessorTest, MultiSymbolUnifiedShardCoLocationAcrossAllTables) {
    test_helpers::TempDir tmp("deep_multi_sym");
    const fs::path pcap_path = tmp.path / "multi.pcap";
    const fs::path out_root = tmp.path / "out";
    constexpr uint64_t kTs0 = 1507209000000000000ULL;

    const std::vector<std::string> syms{"AAPL", "MSFT", "GOOG", "NVDA", "SPY", "QQQ"};
    std::vector<std::vector<uint8_t>> blocks{MakeSystemEventBlock('R', kTs0)};
    uint64_t ts = kTs0 + 1;
    for (const auto& s : syms) {
        blocks.push_back(MakePriceLevelBlock('8', 0x01, ts++, s, 100, 1000000));
        blocks.push_back(MakePriceLevelBlock('5', 0x01, ts++, s, 200, 1001000));
        blocks.push_back(MakeTradeBlock('T', 0x00, ts++, s, 50, 1000500, 100));
        blocks.push_back(MakeTradeBlock('B', 0x00, ts++, s, 50, 1000500, 100));
        blocks.push_back(MakeOfficialPriceBlock('Q', ts++, s, 1000000));
    }
    WriteDeepPcap(pcap_path, blocks);

    DeepProcessor proc(pcap_path.string(), out_root.string(), DeepOptions{.write_deltas = true, .book_depth = 3});
    ASSERT_NO_THROW(proc.InitialPass());

    const fs::path out_dir = out_root / "multi";
    auto collect_shards = [&](const std::string& table) {
        std::map<std::string, int> sym_to_shard;
        const std::string prefix = table + "_";
        for (const auto& entry : ListParquetFiles(out_dir / table)) {
            const std::string stem = entry.stem().string();
            const int shard_idx = std::stoi(stem.substr(prefix.size()));
            auto [tbl, rgs] = test_helpers::ReadParquet(entry);
            EXPECT_GT(rgs, 0);
            auto col = test_helpers::ColumnAs<arrow::StringArray>(*tbl, "symbol");
            for (int64_t r = 0; r < col->length(); ++r) {
                const std::string sym = col->GetString(r);
                auto [it, inserted] = sym_to_shard.emplace(sym, shard_idx);
                if (!inserted) EXPECT_EQ(it->second, shard_idx) << table << " " << sym;
            }
        }
        return sym_to_shard;
    };

    const auto trade_shards = collect_shards("trades");
    ASSERT_EQ(trade_shards.size(), syms.size());
    for (const char* table : {"breaks", "official_prices", "price_level_updates", "book_l2"}) {
        EXPECT_EQ(collect_shards(table), trade_shards) << table;
    }
}
