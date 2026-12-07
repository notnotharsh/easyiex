#include <arrow/api.h>
#include <arrow/io/api.h>
#include <gtest/gtest.h>
#include <parquet/arrow/reader.h>
#include <parquet/file_reader.h>
#include <parquet/metadata.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "processors/tops_processor.h"

#if defined(__SANITIZE_THREAD__)
// System libarrow/libparquet shared libraries are uninstrumented, causing false-positive TSan
// reports on internal synchronization and memory pool reuse across worker threads.
extern "C" const char* __tsan_default_suppressions() {
    return "race:libarrow.so\n"
           "race:libparquet.so\n"
           "race:parquet::default_writer_properties\n"
           "race:arrow::detail::Fingerprintable\n";
}
#endif

namespace {

namespace fs = std::filesystem;

constexpr uint8_t kSessionRegular = 1;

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

void AppendSymbol(std::vector<uint8_t>& buf, std::string_view sym) {
    for (size_t i = 0; i < 8; ++i) {
        buf.push_back(static_cast<uint8_t>(i < sym.size() ? sym[i] : ' '));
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

struct QuoteRow {
    uint64_t timestamp;
    std::string symbol;
    uint32_t bid_size;
    int64_t bid_price;
    int64_t ask_price;
    uint32_t ask_size;
    uint8_t flags;
    uint8_t session;
    auto operator<=>(const QuoteRow&) const = default;
};

struct TradeRow {
    uint64_t timestamp;
    std::string symbol;
    uint32_t size;
    int64_t price;
    int64_t trade_id;
    uint8_t sale_condition_flags;
    uint8_t session;
    auto operator<=>(const TradeRow&) const = default;
};

struct OfficialPriceRow {
    uint64_t timestamp;
    std::string symbol;
    uint8_t price_type;
    int64_t price;
    uint8_t session;
    auto operator<=>(const OfficialPriceRow&) const = default;
};

std::shared_ptr<arrow::Schema> ExpectedQuoteSchema() {
    return arrow::schema({arrow::field("timestamp", arrow::uint64()), arrow::field("symbol", arrow::utf8()),
                          arrow::field("bid_size", arrow::uint32()), arrow::field("bid_price", arrow::int64()),
                          arrow::field("ask_price", arrow::int64()), arrow::field("ask_size", arrow::uint32()),
                          arrow::field("flags", arrow::uint8()), arrow::field("session", arrow::uint8())});
}

std::shared_ptr<arrow::Schema> ExpectedTradeSchema() {
    return arrow::schema({arrow::field("timestamp", arrow::uint64()), arrow::field("symbol", arrow::utf8()),
                          arrow::field("size", arrow::uint32()), arrow::field("price", arrow::int64()),
                          arrow::field("trade_id", arrow::int64()),
                          arrow::field("sale_condition_flags", arrow::uint8()),
                          arrow::field("session", arrow::uint8())});
}

std::shared_ptr<arrow::Schema> ExpectedOfficialPriceSchema() {
    return arrow::schema({arrow::field("timestamp", arrow::uint64()), arrow::field("symbol", arrow::utf8()),
                          arrow::field("price_type", arrow::uint8()), arrow::field("price", arrow::int64()),
                          arrow::field("session", arrow::uint8())});
}

std::vector<fs::path> ListParquetFiles(const fs::path& dir) {
    std::vector<fs::path> paths;
    for (const auto& entry : fs::directory_iterator(dir)) {
        if (entry.path().extension() == ".parquet") paths.push_back(entry.path());
    }
    std::sort(paths.begin(), paths.end());
    return paths;
}

struct LoadedShard {
    std::shared_ptr<arrow::Table> table;
    std::shared_ptr<parquet::FileMetaData> meta;
    std::shared_ptr<arrow::Schema> dict_schema;
};

arrow::Result<LoadedShard> ReadParquetShard(const fs::path& path) {
    ARROW_ASSIGN_OR_RAISE(auto infile, arrow::io::ReadableFile::Open(path.string()));
    ARROW_ASSIGN_OR_RAISE(auto reader, parquet::arrow::OpenFile(infile, arrow::default_memory_pool()));
    ARROW_ASSIGN_OR_RAISE(auto table, reader->ReadTable());
    ARROW_ASSIGN_OR_RAISE(auto combined, table->CombineChunks());

    parquet::ArrowReaderProperties props;
    props.set_read_dictionary(1, true);
    parquet::arrow::FileReaderBuilder builder;
    ARROW_RETURN_NOT_OK(builder.OpenFile(path.string()));
    builder.properties(props);
    ARROW_ASSIGN_OR_RAISE(auto dict_reader, builder.Build());
    std::shared_ptr<arrow::Schema> dict_schema;
    ARROW_RETURN_NOT_OK(dict_reader->GetSchema(&dict_schema));
    return LoadedShard{combined, reader->parquet_reader()->metadata(), dict_schema};
}

// Reads every .parquet shard in `dir`, validating exact Arrow schema (column names & types)
// and confirming the `symbol` column is persisted with Parquet RLE_DICTIONARY encoding and
// reads back as an Arrow utf8 dictionary when read_dictionary is enabled.
std::vector<std::shared_ptr<arrow::Table>> ReadAndValidateShards(
    const fs::path& dir, const std::shared_ptr<arrow::Schema>& expected_schema) {
    std::vector<std::shared_ptr<arrow::Table>> shards;
    for (const auto& path : ListParquetFiles(dir)) {
        auto shard_res = ReadParquetShard(path);
        if (!shard_res.ok()) {
            ADD_FAILURE() << path.filename() << ": " << shard_res.status().ToString();
            continue;
        }
        const auto& [table, meta, dict_schema] = *shard_res;
        if (!table->schema()->Equals(*expected_schema, /*check_metadata=*/false)) {
            ADD_FAILURE() << "Schema mismatch in " << path.filename() << "\nActual:\n"
                          << table->schema()->ToString() << "\nExpected:\n"
                          << expected_schema->ToString();
            continue;
        }
        EXPECT_GT(meta->num_row_groups(), 0);
        for (int rg = 0; rg < meta->num_row_groups(); ++rg) {
            auto col = meta->RowGroup(rg)->ColumnChunk(1);
            EXPECT_TRUE(col->has_dictionary_page()) << path.filename();
            const auto& encs = col->encodings();
            EXPECT_NE(std::find(encs.begin(), encs.end(), parquet::Encoding::RLE_DICTIONARY), encs.end())
                << path.filename();
        }
        EXPECT_TRUE(dict_schema && dict_schema->num_fields() > 1 &&
                    dict_schema->field(1)->type()->Equals(arrow::dictionary(arrow::int32(), arrow::utf8())))
            << path.filename();
        shards.push_back(table);
    }
    return shards;
}

template <typename ArrayT>
const ArrayT& Col(const std::shared_ptr<arrow::Table>& table, int col_idx) {
    return static_cast<const ArrayT&>(*table->column(col_idx)->chunk(0));
}

std::vector<QuoteRow> ExtractQuotes(const std::shared_ptr<arrow::Table>& t) {
    std::vector<QuoteRow> rows;
    rows.reserve(static_cast<size_t>(t->num_rows()));
    for (int64_t i = 0; i < t->num_rows(); ++i) {
        rows.push_back({Col<arrow::UInt64Array>(t, 0).Value(i), Col<arrow::StringArray>(t, 1).GetString(i),
                        Col<arrow::UInt32Array>(t, 2).Value(i), Col<arrow::Int64Array>(t, 3).Value(i),
                        Col<arrow::Int64Array>(t, 4).Value(i), Col<arrow::UInt32Array>(t, 5).Value(i),
                        Col<arrow::UInt8Array>(t, 6).Value(i), Col<arrow::UInt8Array>(t, 7).Value(i)});
    }
    return rows;
}

std::vector<TradeRow> ExtractTrades(const std::shared_ptr<arrow::Table>& t) {
    std::vector<TradeRow> rows;
    rows.reserve(static_cast<size_t>(t->num_rows()));
    for (int64_t i = 0; i < t->num_rows(); ++i) {
        rows.push_back({Col<arrow::UInt64Array>(t, 0).Value(i), Col<arrow::StringArray>(t, 1).GetString(i),
                        Col<arrow::UInt32Array>(t, 2).Value(i), Col<arrow::Int64Array>(t, 3).Value(i),
                        Col<arrow::Int64Array>(t, 4).Value(i), Col<arrow::UInt8Array>(t, 5).Value(i),
                        Col<arrow::UInt8Array>(t, 6).Value(i)});
    }
    return rows;
}

std::vector<OfficialPriceRow> ExtractOfficialPrices(const std::shared_ptr<arrow::Table>& t) {
    std::vector<OfficialPriceRow> rows;
    rows.reserve(static_cast<size_t>(t->num_rows()));
    for (int64_t i = 0; i < t->num_rows(); ++i) {
        rows.push_back({Col<arrow::UInt64Array>(t, 0).Value(i), Col<arrow::StringArray>(t, 1).GetString(i),
                        Col<arrow::UInt8Array>(t, 2).Value(i), Col<arrow::Int64Array>(t, 3).Value(i),
                        Col<arrow::UInt8Array>(t, 4).Value(i)});
    }
    return rows;
}

template <typename ExtractFn>
auto ReadAllRows(const fs::path& dir, const std::shared_ptr<arrow::Schema>& schema, ExtractFn extract) {
    using RowT = typename decltype(extract(std::shared_ptr<arrow::Table>{}))::value_type;
    std::vector<RowT> all;
    for (const auto& table : ReadAndValidateShards(dir, schema)) {
        auto rows = extract(table);
        all.insert(all.end(), rows.begin(), rows.end());
    }
    std::sort(all.begin(), all.end());
    return all;
}

class TopsProcessorE2E : public ::testing::Test {
protected:
    void SetUp() override {
        orig_cwd_ = fs::current_path();
        const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        tmp_dir_ = fs::temp_directory_path() / ("easyiex_e2e_" + std::string(info->name()));
        fs::remove_all(tmp_dir_);
        fs::create_directories(tmp_dir_);
        fs::current_path(tmp_dir_);
    }

    void TearDown() override {
        std::error_code ec;
        fs::current_path(orig_cwd_, ec);
        fs::remove_all(tmp_dir_, ec);
    }

    fs::path RunPcap(const std::string& stem, const std::vector<std::vector<uint8_t>>& frames) {
        const fs::path pcap_path = tmp_dir_ / (stem + ".pcap");
        WriteSyntheticPcap(pcap_path, frames);
        TopsProcessor processor(pcap_path.string());
        processor.InitialPass();
        return tmp_dir_ / "output" / stem;
    }

    fs::path orig_cwd_;
    fs::path tmp_dir_;
};

}  // namespace

TEST_F(TopsProcessorE2E, ParsesSyntheticPcapIntoAllTablesWithExactSchemasAndValues) {
    auto frame1 = BuildUdpIexFrame({
        MakeSystemEventMsg(0x52, 1000),  // Regular hours ('R')
        MakeQuoteUpdateMsg(0x40, 1001, "AAPL", 100, 1502500, 1502600, 200),
        MakeTradeMsg(0x54, 0x80, 1002, "AAPL", 50, 1502500, 9001),
    });
    auto frame2 = BuildUdpIexFrame({
        MakeTradeMsg(0x42, 0x10, 1003, "BRK.B", 50, 412345600, 9002),
        MakeOfficialPriceMsg(0x51, 1004, "SPY", 2551000),       // Opening ('Q')
        MakeOfficialPriceMsg(0x4d, 1005, "ABCDEFGH", 2569900),  // Closing ('M'), 8-char symbol
    });

    const fs::path out_dir = RunPcap("synthetic_tops", {frame1, frame2});

    EXPECT_EQ(ReadAllRows(out_dir / "quotes", ExpectedQuoteSchema(), ExtractQuotes),
              (std::vector<QuoteRow>{{1001, "AAPL", 100, 1502500, 1502600, 200, 0x40, kSessionRegular}}));
    EXPECT_EQ(ReadAllRows(out_dir / "trades", ExpectedTradeSchema(), ExtractTrades),
              (std::vector<TradeRow>{{1002, "AAPL", 50, 1502500, 9001, 0x80, kSessionRegular}}));
    EXPECT_EQ(ReadAllRows(out_dir / "breaks", ExpectedTradeSchema(), ExtractTrades),
              (std::vector<TradeRow>{{1003, "BRK.B", 50, 412345600, 9002, 0x10, kSessionRegular}}));
    EXPECT_EQ(ReadAllRows(out_dir / "official_prices", ExpectedOfficialPriceSchema(), ExtractOfficialPrices),
              (std::vector<OfficialPriceRow>{{1004, "SPY", 0x51, 2551000, kSessionRegular},
                                             {1005, "ABCDEFGH", 0x4d, 2569900, kSessionRegular}}));
}

TEST_F(TopsProcessorE2E, HandlesEmptyAndHeaderOnlyPcapInputs) {
    const std::vector<std::pair<std::string, std::vector<std::vector<uint8_t>>>> cases = {
        {"empty_pcap", {}},                                                  // 24-byte global header only
        {"header_only_pcap", {BuildUdpIexFrame({}), BuildUdpIexFrame({})}},  // 0-message heartbeats
    };
    for (const auto& [stem, frames] : cases) {
        const fs::path out_dir = RunPcap(stem, frames);
        for (const char* subdir : {"quotes", "trades", "breaks", "official_prices"}) {
            ASSERT_TRUE(fs::exists(out_dir / subdir));
            EXPECT_TRUE(ListParquetFiles(out_dir / subdir).empty()) << stem << "/" << subdir;
        }
    }
}
