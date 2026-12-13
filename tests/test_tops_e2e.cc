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
#include <limits>
#include <map>
#include <memory>
#include <set>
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

constexpr uint8_t kSessionPreMarket = 0;
constexpr uint8_t kSessionRegular = 1;
constexpr uint8_t kSessionPostMarket = 2;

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

std::vector<uint8_t> MakeRawBlock(uint8_t msg_type, uint16_t body_len, uint8_t b3 = 0x00) {
    std::vector<uint8_t> msg;
    AppendLE16(msg, body_len);
    if (body_len > 0) {
        msg.push_back(msg_type);
        msg.resize(size_t{2} + body_len, 0x00);
        if (body_len > 1) msg[3] = b3;
    }
    return msg;
}

std::vector<uint8_t> GrowBlock(std::vector<uint8_t> msg, size_t extra_bytes) {
    const uint16_t new_len = static_cast<uint16_t>((msg.size() - 2) + extra_bytes);
    msg[0] = static_cast<uint8_t>(new_len & 0xFF);
    msg[1] = static_cast<uint8_t>((new_len >> 8) & 0xFF);
    msg.insert(msg.end(), extra_bytes, 0xAB);
    return msg;
}

std::vector<uint8_t> BuildUdpIexFrame(const std::vector<std::vector<uint8_t>>& blocks, uint8_t ip_ihl = 5) {
    std::vector<uint8_t> payload;
    for (const auto& b : blocks) {
        payload.insert(payload.end(), b.begin(), b.end());
    }

    std::vector<uint8_t> frame;
    // Ethernet header (14 bytes)
    frame.insert(frame.end(), 14, 0x00);
    // IPv4 header (ip_ihl * 4 bytes): version=4, protocol=UDP (17 at offset +9), optional IPv4 options
    std::vector<uint8_t> ip(static_cast<size_t>(ip_ihl) * 4, 0x00);
    ip[0] = static_cast<uint8_t>(0x40 | (ip_ihl & 0x0F));
    ip[9] = 17;
    for (size_t i = 20; i < ip.size(); ++i)
        ip[i] = (i + 1 < ip.size()) ? 0x01 : 0x00;  // NOP options + End-of-Options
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

using ShardMap = std::map<std::string, std::map<std::string, int>>;

ShardMap ParseShardMapJson(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    EXPECT_TRUE(in.is_open()) << path;
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    size_t pos = 0;
    auto skip_ws = [&] {
        while (pos < text.size() && std::string_view(" \t\r\n").find(text[pos]) != std::string_view::npos)
            ++pos;
    };
    auto expect = [&](char ch) {
        skip_ws();
        if (pos >= text.size() || text[pos] != ch) {
            ADD_FAILURE() << "Expected '" << ch << "' at offset " << pos << " in " << path;
            pos = text.size();
            return;
        }
        ++pos;
    };
    auto parse_str = [&] {
        expect('"');
        const size_t start = pos;
        while (pos < text.size() && text[pos] != '"')
            ++pos;
        std::string out = text.substr(start, pos - start);
        expect('"');
        return out;
    };
    auto parse_obj = [&](auto&& on_entry) {
        expect('{');
        skip_ws();
        for (bool first = true; pos < text.size() && text[pos] != '}'; first = false) {
            if (!first) expect(',');
            std::string key = parse_str();
            expect(':');
            on_entry(std::move(key));
            skip_ws();
        }
        expect('}');
    };

    ShardMap result;
    parse_obj([&](std::string table) {
        std::map<std::string, int> entries;
        parse_obj([&](std::string sym) {
            skip_ws();
            const size_t start = pos;
            int val = 0;
            while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9')
                val = val * 10 + (text[pos++] - '0');
            EXPECT_GT(pos, start);
            EXPECT_TRUE(entries.emplace(std::move(sym), val).second);
        });
        EXPECT_TRUE(result.emplace(std::move(table), std::move(entries)).second);
    });
    skip_ws();
    EXPECT_EQ(pos, text.size());
    return result;
}

void VerifyShardMapConsistency(const fs::path& out_dir) {
    const ShardMap shard_map = ParseShardMapJson(out_dir / "shard_map.json");
    ASSERT_EQ(shard_map.size(), 4u);
    for (const std::string table_name : {"quotes", "trades", "breaks", "official_prices"}) {
        ASSERT_TRUE(shard_map.contains(table_name)) << table_name;
        const auto& mapped = shard_map.at(table_name);
        const std::string prefix = table_name + "_";
        std::map<int, std::set<std::string>> actual_shards;
        for (const auto& path : ListParquetFiles(out_dir / table_name)) {
            const std::string stem = path.stem().string();
            ASSERT_TRUE(stem.starts_with(prefix)) << stem;
            const int shard_idx = std::stoi(stem.substr(prefix.size()));
            auto shard_res = ReadParquetShard(path);
            ASSERT_TRUE(shard_res.ok()) << shard_res.status().ToString();
            const auto& sym_col = Col<arrow::StringArray>(shard_res->table, 1);
            for (int64_t r = 0; r < sym_col.length(); ++r) {
                const std::string sym = sym_col.GetString(r);
                ASSERT_TRUE(mapped.contains(sym)) << table_name << ": unmapped symbol " << sym;
                EXPECT_EQ(mapped.at(sym), shard_idx) << table_name << ": shard mismatch for " << sym;
                actual_shards[shard_idx].insert(sym);
            }
        }
        std::set<int> mapped_shards;
        for (const auto& [sym, shard_idx] : mapped) {
            mapped_shards.insert(shard_idx);
            ASSERT_TRUE(actual_shards.contains(shard_idx)) << table_name << ": missing shard file " << shard_idx;
            EXPECT_TRUE(actual_shards.at(shard_idx).contains(sym)) << table_name << ": missing symbol " << sym;
        }
        EXPECT_EQ(mapped_shards.size(), actual_shards.size()) << table_name;
    }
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

    fs::path RunPcap(const std::string& stem, const std::vector<std::vector<uint8_t>>& frames,
                     uint64_t* truncated_count = nullptr) {
        const fs::path pcap_path = tmp_dir_ / (stem + ".pcap");
        WriteSyntheticPcap(pcap_path, frames);
        TopsProcessor processor(pcap_path.string());
        processor.InitialPass();
        if (truncated_count) *truncated_count = processor.TruncatedMessageCount();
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
        VerifyShardMapConsistency(out_dir);
    }
}

TEST_F(TopsProcessorE2E, MultiFrameFullDaySessionTransitionsAcrossAllTables) {
    std::vector<QuoteRow> exp_quotes;
    std::vector<TradeRow> exp_trades, exp_breaks;
    std::vector<OfficialPriceRow> exp_official;

    auto emit_all = [&](std::vector<std::vector<uint8_t>>& blocks, uint64_t ts, uint8_t session) {
        blocks.push_back(MakeQuoteUpdateMsg(0x40, ts, "AAPL", 100, 1500000, 1500100, 200));
        blocks.push_back(MakeTradeMsg(0x54, 0x80, ts + 1, "MSFT", 50, 3200000, static_cast<int64_t>(ts)));
        blocks.push_back(MakeTradeMsg(0x42, 0x10, ts + 2, "SPY", 25, 4500000, static_cast<int64_t>(ts + 1)));
        blocks.push_back(MakeOfficialPriceMsg(0x51, ts + 3, "QQQ", 3800000));
        exp_quotes.push_back({ts, "AAPL", 100, 1500000, 1500100, 200, 0x40, session});
        exp_trades.push_back({ts + 1, "MSFT", 50, 3200000, static_cast<int64_t>(ts), 0x80, session});
        exp_breaks.push_back({ts + 2, "SPY", 25, 4500000, static_cast<int64_t>(ts + 1), 0x10, session});
        exp_official.push_back({ts + 3, "QQQ", 0x51, 3800000, session});
    };

    struct Stage {
        std::vector<uint8_t> events;
        uint8_t expected_session;
    };
    const std::vector<std::vector<Stage>> frame_specs = {
        {{{}, kSessionPreMarket}},                                  // default PreMarket
        {{{'R'}, kSessionRegular}, {{'Z'}, kSessionRegular}},       // 'R' -> Regular; unknown 'Z' preserves Regular
        {{{'M'}, kSessionPostMarket}, {{'S'}, kSessionPreMarket}},  // 'M' -> PostMarket; 'S' -> PreMarket
        {{{'R', 'E'}, kSessionPostMarket}},                         // Regular -> 'E' PostMarket
        {{{'S', 'C'}, kSessionPostMarket}, {{0xFF}, kSessionPostMarket}},  // 'C' -> PostMarket; unknown preserves
    };

    std::vector<std::vector<uint8_t>> frames;
    uint64_t ts = 100;
    for (const auto& stages : frame_specs) {
        std::vector<std::vector<uint8_t>> blocks;
        for (const auto& [events, expected_session] : stages) {
            for (uint8_t ev : events)
                blocks.push_back(MakeSystemEventMsg(ev, ts - 1));
            emit_all(blocks, ts, expected_session);
            ts += 100;
        }
        frames.push_back(BuildUdpIexFrame(blocks));
    }

    uint64_t truncated = 999;
    const fs::path out_dir = RunPcap("session_transitions", frames, &truncated);
    EXPECT_EQ(truncated, 0u);
    EXPECT_EQ(ReadAllRows(out_dir / "quotes", ExpectedQuoteSchema(), ExtractQuotes), exp_quotes);
    EXPECT_EQ(ReadAllRows(out_dir / "trades", ExpectedTradeSchema(), ExtractTrades), exp_trades);
    EXPECT_EQ(ReadAllRows(out_dir / "breaks", ExpectedTradeSchema(), ExtractTrades), exp_breaks);
    EXPECT_EQ(ReadAllRows(out_dir / "official_prices", ExpectedOfficialPriceSchema(), ExtractOfficialPrices),
              exp_official);
    VerifyShardMapConsistency(out_dir);
}

TEST_F(TopsProcessorE2E, MixedMalformedGrownSkippedAndTrailingBlocksPreserveValidRows) {
    // Frame 1: valid before + skipped spin types + unknown types + 5 truncated messages + grown messages + valid after
    std::vector<std::vector<uint8_t>> f1 = {
        MakeSystemEventMsg('R', 1000),
        MakeQuoteUpdateMsg(0x40, 1001, "AAPL", 100, 1500000, 1500100, 200),
    };
    for (auto [type, len] : std::vector<std::pair<uint8_t, uint16_t>>{
             {'D', 31}, {'H', 22}, {'I', 18}, {'O', 18}, {'P', 19}, {'A', 80}, {0x5a, 10}, {0xfe, 16}}) {
        f1.push_back(MakeRawBlock(type, len));
    }
    f1.push_back(MakeRawBlock('S', 9, 'M'));  // truncated SystemEvent (11 < 12): session must stay Regular
    for (auto [type, len] : std::vector<std::pair<uint8_t, uint16_t>>{{'Q', 41}, {'T', 37}, {'B', 37}, {'X', 25}}) {
        f1.push_back(MakeRawBlock(type, len));
    }
    f1.push_back(MakeQuoteUpdateMsg(0x00, 1002, "AAPL", 110, 1500200, 1500300, 210));  // still Regular
    f1.push_back(GrowBlock(MakeSystemEventMsg('M', 1003), 6));                         // grown -> PostMarket
    f1.push_back(GrowBlock(MakeQuoteUpdateMsg(0x20, 1004, "MSFT", 300, 3100000, 3100100, 400), 6));
    f1.push_back(GrowBlock(MakeTradeMsg(0x54, 0x80, 1005, "MSFT", 75, 3100000, 7001), 6));
    f1.push_back(GrowBlock(MakeTradeMsg(0x42, 0x10, 1006, "MSFT", 25, 3100000, 7002), 6));
    f1.push_back(GrowBlock(MakeOfficialPriceMsg(0x4d, 1007, "MSFT", 3100500), 6));
    f1.push_back(MakeTradeMsg(0x54, 0x00, 1008, "AAPL", 40, 1500250, 7003));

    // Frame 2: valid break before zero-length block; trailing quote after zero-length block must be ignored
    auto frame2 = BuildUdpIexFrame({MakeTradeMsg(0x42, 0x01, 2001, "AAPL", 10, 1500250, 7004),
                                    {0x00, 0x00},
                                    MakeQuoteUpdateMsg(0x00, 2002, "DROP1", 1, 100, 200, 1)});
    // Frame 3: valid official price before truncated trailing block whose declared length (42) exceeds payload (10)
    auto frame3 =
        BuildUdpIexFrame({MakeOfficialPriceMsg(0x51, 3001, "AAPL", 1500000), {42, 0, 'Q', 0, 0, 0, 0, 0, 0, 0, 0, 0}});
    // Frame 4: valid quote before 1-byte trailing length-prefix fragment
    auto frame4 = BuildUdpIexFrame({MakeQuoteUpdateMsg(0x00, 4001, "NVDA", 50, 9000000, 9000500, 60), {0x0a}});
    // Frame 5: valid frame after malformed tails to verify cross-frame recovery
    auto frame5 =
        BuildUdpIexFrame({MakeSystemEventMsg('S', 5000), MakeTradeMsg(0x54, 0x00, 5001, "NVDA", 15, 9000250, 7005)});

    uint64_t truncated = 0;
    const fs::path out_dir =
        RunPcap("malformed_and_grown", {BuildUdpIexFrame(f1), frame2, frame3, frame4, frame5}, &truncated);
    EXPECT_EQ(truncated, 5u);

    EXPECT_EQ(ReadAllRows(out_dir / "quotes", ExpectedQuoteSchema(), ExtractQuotes),
              (std::vector<QuoteRow>{{1001, "AAPL", 100, 1500000, 1500100, 200, 0x40, kSessionRegular},
                                     {1002, "AAPL", 110, 1500200, 1500300, 210, 0x00, kSessionRegular},
                                     {1004, "MSFT", 300, 3100000, 3100100, 400, 0x20, kSessionPostMarket},
                                     {4001, "NVDA", 50, 9000000, 9000500, 60, 0x00, kSessionPostMarket}}));
    EXPECT_EQ(ReadAllRows(out_dir / "trades", ExpectedTradeSchema(), ExtractTrades),
              (std::vector<TradeRow>{{1005, "MSFT", 75, 3100000, 7001, 0x80, kSessionPostMarket},
                                     {1008, "AAPL", 40, 1500250, 7003, 0x00, kSessionPostMarket},
                                     {5001, "NVDA", 15, 9000250, 7005, 0x00, kSessionPreMarket}}));
    EXPECT_EQ(ReadAllRows(out_dir / "breaks", ExpectedTradeSchema(), ExtractTrades),
              (std::vector<TradeRow>{{1006, "MSFT", 25, 3100000, 7002, 0x10, kSessionPostMarket},
                                     {2001, "AAPL", 10, 1500250, 7004, 0x01, kSessionPostMarket}}));
    EXPECT_EQ(ReadAllRows(out_dir / "official_prices", ExpectedOfficialPriceSchema(), ExtractOfficialPrices),
              (std::vector<OfficialPriceRow>{{1007, "MSFT", 0x4d, 3100500, kSessionPostMarket},
                                             {3001, "AAPL", 0x51, 1500000, kSessionPostMarket}}));
    VerifyShardMapConsistency(out_dir);
}

TEST_F(TopsProcessorE2E, Ipv4OptionsExtremeNumericBoundariesAndShardMapConsistency) {
    constexpr uint64_t kU64Max = std::numeric_limits<uint64_t>::max();
    constexpr uint32_t kU32Max = std::numeric_limits<uint32_t>::max();
    constexpr int64_t kI64Min = std::numeric_limits<int64_t>::min();
    constexpr int64_t kI64Max = std::numeric_limits<int64_t>::max();

    // IPv4 with options (IHL=6 -> 24-byte IP header) carrying extreme boundary values across multiple shards
    auto frame_ihl6 = BuildUdpIexFrame(
        {
            MakeSystemEventMsg('R', 0),
            MakeQuoteUpdateMsg(0xFF, kU64Max, "AAPL", 0, kI64Min, kI64Max, 0),
            MakeQuoteUpdateMsg(0x00, 0, "MSFT", kU32Max, -123456, -1, kU32Max),
            MakeQuoteUpdateMsg(0x01, 10, "IWM", 0, 0, 0, 0),
            MakeTradeMsg(0x54, 0xFF, kU64Max, "GOOG", 0, kI64Min, kI64Max),
            MakeTradeMsg(0x54, 0x00, 11, "META", kU32Max, -50000, 0),
            MakeTradeMsg(0x42, 0xFF, kU64Max, "NVDA", 0, kI64Max, kI64Min),
            MakeTradeMsg(0x42, 0x00, 12, "DIA", 0, -9999, -1),
            MakeOfficialPriceMsg(0x51, kU64Max, "SPY", kI64Min),
            MakeOfficialPriceMsg(0x4d, 0, "QQQ", kI64Max),
            MakeOfficialPriceMsg(0x51, 13, "TSLA", -1),
        },
        /*ip_ihl=*/6);
    auto frame_ihl5 = BuildUdpIexFrame({MakeQuoteUpdateMsg(0x02, 20, "AMZN", 10, 1800000, 1800100, 20),
                                        MakeTradeMsg(0x54, 0x04, 21, "NFLX", 5, 6500000, 42)});

    uint64_t truncated = 999;
    const fs::path out_dir = RunPcap("ipv4_options_and_boundaries", {frame_ihl6, frame_ihl5}, &truncated);
    EXPECT_EQ(truncated, 0u);

    EXPECT_EQ(ReadAllRows(out_dir / "quotes", ExpectedQuoteSchema(), ExtractQuotes),
              (std::vector<QuoteRow>{{0, "MSFT", kU32Max, -123456, -1, kU32Max, 0x00, kSessionRegular},
                                     {10, "IWM", 0, 0, 0, 0, 0x01, kSessionRegular},
                                     {20, "AMZN", 10, 1800000, 1800100, 20, 0x02, kSessionRegular},
                                     {kU64Max, "AAPL", 0, kI64Min, kI64Max, 0, 0xFF, kSessionRegular}}));
    EXPECT_EQ(ReadAllRows(out_dir / "trades", ExpectedTradeSchema(), ExtractTrades),
              (std::vector<TradeRow>{{11, "META", kU32Max, -50000, 0, 0x00, kSessionRegular},
                                     {21, "NFLX", 5, 6500000, 42, 0x04, kSessionRegular},
                                     {kU64Max, "GOOG", 0, kI64Min, kI64Max, 0xFF, kSessionRegular}}));
    EXPECT_EQ(ReadAllRows(out_dir / "breaks", ExpectedTradeSchema(), ExtractTrades),
              (std::vector<TradeRow>{{12, "DIA", 0, -9999, -1, 0x00, kSessionRegular},
                                     {kU64Max, "NVDA", 0, kI64Max, kI64Min, 0xFF, kSessionRegular}}));
    EXPECT_EQ(ReadAllRows(out_dir / "official_prices", ExpectedOfficialPriceSchema(), ExtractOfficialPrices),
              (std::vector<OfficialPriceRow>{{0, "QQQ", 0x4d, kI64Max, kSessionRegular},
                                             {13, "TSLA", 0x51, -1, kSessionRegular},
                                             {kU64Max, "SPY", 0x51, kI64Min, kSessionRegular}}));
    VerifyShardMapConsistency(out_dir);
}
