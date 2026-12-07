#include <arrow/api.h>
#include <arrow/io/api.h>
#include <gtest/gtest.h>
#include <parquet/arrow/reader.h>

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "processors/tops_processor.h"

namespace {

void AppendLE16(std::vector<uint8_t>& buf, uint16_t v) {
    buf.push_back(static_cast<uint8_t>(v & 0xFF));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
}

void AppendLE32(std::vector<uint8_t>& buf, uint32_t v) {
    for (int i = 0; i < 4; ++i)
        buf.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
}

void AppendLE64(std::vector<uint8_t>& buf, uint64_t v) {
    for (int i = 0; i < 8; ++i)
        buf.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
}

void AppendSymbol(std::vector<uint8_t>& buf, const char* sym) {
    for (int i = 0; i < 8; ++i) {
        buf.push_back(static_cast<uint8_t>(sym[i]));
    }
}

std::vector<uint8_t> MakeSystemEventMsg(uint8_t event_code, uint64_t ts) {
    std::vector<uint8_t> msg;
    AppendLE16(msg, 10);  // message length (excludes length prefix)
    msg.push_back(0x53);  // System Event ('S')
    msg.push_back(event_code);
    AppendLE64(msg, ts);
    return msg;
}

std::vector<uint8_t> MakeQuoteUpdateMsg(uint8_t flags, uint64_t ts, const char* sym, uint32_t bid_size,
                                        int64_t bid_price, int64_t ask_price, uint32_t ask_size) {
    std::vector<uint8_t> msg;
    AppendLE16(msg, 42);  // Quote Update message body length
    msg.push_back(0x51);  // Quote Update ('Q')
    msg.push_back(flags);
    AppendLE64(msg, ts);
    AppendSymbol(msg, sym);
    AppendLE32(msg, bid_size);
    AppendLE64(msg, static_cast<uint64_t>(bid_price));
    AppendLE64(msg, static_cast<uint64_t>(ask_price));
    AppendLE32(msg, ask_size);
    return msg;
}

std::vector<uint8_t> MakeTradeMsg(uint8_t msg_type, uint8_t flags, uint64_t ts, const char* sym, uint32_t size,
                                  int64_t price, int64_t trade_id) {
    std::vector<uint8_t> msg;
    AppendLE16(msg, 38);  // Trade Report / Break body length
    msg.push_back(msg_type);
    msg.push_back(flags);
    AppendLE64(msg, ts);
    AppendSymbol(msg, sym);
    AppendLE32(msg, size);
    AppendLE64(msg, static_cast<uint64_t>(price));
    AppendLE64(msg, static_cast<uint64_t>(trade_id));
    return msg;
}

std::vector<uint8_t> MakeOfficialPriceMsg(uint8_t price_type, uint64_t ts, const char* sym, int64_t price) {
    std::vector<uint8_t> msg;
    AppendLE16(msg, 26);  // Official Price body length
    msg.push_back(0x58);  // Official Price ('X')
    msg.push_back(price_type);
    AppendLE64(msg, ts);
    AppendSymbol(msg, sym);
    AppendLE64(msg, static_cast<uint64_t>(price));
    return msg;
}

std::vector<uint8_t> BuildUdpIexFrame(const std::vector<std::vector<uint8_t>>& blocks) {
    std::vector<uint8_t> payload;
    for (const auto& b : blocks) {
        payload.insert(payload.end(), b.begin(), b.end());
    }

    std::vector<uint8_t> frame;
    // Ethernet header (14 bytes)
    frame.insert(frame.end(), 14, 0x00);
    // IPv4 header (20 bytes): IHL=5 (0x45), protocol=UDP (17 at offset +9)
    std::vector<uint8_t> ip(20, 0x00);
    ip[0] = 0x45;
    ip[9] = 17;
    frame.insert(frame.end(), ip.begin(), ip.end());
    // UDP header (8 bytes)
    frame.insert(frame.end(), 8, 0x00);

    // IEX-TP header (40 bytes)
    frame.push_back(1);                                        // version
    frame.push_back(0);                                        // reserved
    AppendLE16(frame, 0x8003);                                 // TOPS 1.6 protocol ID
    AppendLE32(frame, 1);                                      // channel_id
    AppendLE32(frame, 1);                                      // session_id
    AppendLE16(frame, static_cast<uint16_t>(payload.size()));  // payload_length
    AppendLE16(frame, static_cast<uint16_t>(blocks.size()));   // message_count
    AppendLE64(frame, 0);                                      // stream_offset
    AppendLE64(frame, 1);                                      // first_message_sequence_number
    AppendLE64(frame, 1507200000000000000ULL);                 // timestamp

    frame.insert(frame.end(), payload.begin(), payload.end());
    return frame;
}

void WriteSyntheticPcap(const std::filesystem::path& path, const std::vector<std::vector<uint8_t>>& frames) {
    std::vector<uint8_t> file;
    // PCAP global header (24 bytes, little-endian)
    AppendLE32(file, 0xa1b2c3d4u);  // magic
    AppendLE16(file, 2);            // version_major
    AppendLE16(file, 4);            // version_minor
    AppendLE32(file, 0);            // thiszone
    AppendLE32(file, 0);            // sigfigs
    AppendLE32(file, 65535);        // snaplen
    AppendLE32(file, 1);            // LINKTYPE_ETHERNET

    for (const auto& f : frames) {
        AppendLE32(file, 1507200000u);                      // ts_sec
        AppendLE32(file, 0u);                               // ts_usec
        AppendLE32(file, static_cast<uint32_t>(f.size()));  // incl_len
        AppendLE32(file, static_cast<uint32_t>(f.size()));  // orig_len
        file.insert(file.end(), f.begin(), f.end());
    }

    std::ofstream out(path, std::ios::binary);
    ASSERT_TRUE(out.is_open());
    out.write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
}

int64_t CountParquetRowsInDir(const std::filesystem::path& dir) {
    int64_t total = 0;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        if (entry.path().extension() != ".parquet") continue;
        auto infile = arrow::io::ReadableFile::Open(entry.path().string()).ValueOrDie();
        auto reader = parquet::arrow::OpenFile(infile, arrow::default_memory_pool()).ValueOrDie();
        std::shared_ptr<arrow::Table> table;
        PARQUET_THROW_NOT_OK(reader->ReadTable(&table));
        total += table->num_rows();
    }
    return total;
}

}  // namespace

TEST(TopsProcessorE2E, ParsesSyntheticPcapIntoAllTables) {
    namespace fs = std::filesystem;
    const fs::path orig_cwd = fs::current_path();
    const fs::path tmp_dir = fs::temp_directory_path() / "easyiex_e2e_test";
    fs::remove_all(tmp_dir);
    fs::create_directories(tmp_dir);

    struct CwdGuard {
        fs::path orig;
        fs::path tmp;
        ~CwdGuard() {
            std::error_code ec;
            fs::current_path(orig, ec);
            fs::remove_all(tmp, ec);
        }
    } guard{orig_cwd, tmp_dir};

    fs::current_path(tmp_dir);
    const fs::path pcap_path = tmp_dir / "synthetic_tops.pcap";

    auto frame1 = BuildUdpIexFrame({
        MakeSystemEventMsg(0x52, 1000),  // Regular hours ('R')
        MakeQuoteUpdateMsg(0x00, 1001, "AAPL    ", 100, 1502500, 1502600, 200),
        MakeTradeMsg(0x54, 0x00, 1002, "AAPL    ", 50, 1502500, 9001),
    });
    auto frame2 = BuildUdpIexFrame({
        MakeTradeMsg(0x42, 0x00, 1003, "AAPL    ", 50, 1502500, 9001),  // Trade break
        MakeOfficialPriceMsg(0x51, 1004, "SPY     ", 2551000),          // Opening official price
    });
    WriteSyntheticPcap(pcap_path, {frame1, frame2});

    TopsProcessor processor(pcap_path.string());
    processor.InitialPass();

    const fs::path out_dir = tmp_dir / "output" / "synthetic_tops";
    EXPECT_EQ(CountParquetRowsInDir(out_dir / "quotes"), 1);
    EXPECT_EQ(CountParquetRowsInDir(out_dir / "trades"), 1);
    EXPECT_EQ(CountParquetRowsInDir(out_dir / "breaks"), 1);
    EXPECT_EQ(CountParquetRowsInDir(out_dir / "official_prices"), 1);
}
