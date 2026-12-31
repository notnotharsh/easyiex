#include <arrow/api.h>
#include <arrow/io/api.h>
#include <gtest/gtest.h>
#include <parquet/arrow/reader.h>
#include <parquet/file_reader.h>
#include <parquet/metadata.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "processors/deep_processor.h"
#include "test_parquet_helpers.h"

extern char** environ;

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

std::vector<uint8_t> WrapBlock(const std::vector<uint8_t>& body) {
    std::vector<uint8_t> block;
    AppendLE<uint16_t>(block, static_cast<uint16_t>(body.size()));
    block.insert(block.end(), body.begin(), body.end());
    return block;
}

std::vector<uint8_t> MakeSystemEvent(uint8_t code, uint64_t ts) {
    std::vector<uint8_t> b = {0x53, code};
    AppendLE<uint64_t>(b, ts);
    return WrapBlock(b);
}

std::vector<uint8_t> MakePriceLevel(uint8_t side_type, uint8_t flags, uint64_t ts, std::string_view sym, uint32_t size,
                                    int64_t price) {
    std::vector<uint8_t> b = {side_type, flags};
    AppendLE<uint64_t>(b, ts);
    AppendSymbol(b, sym);
    AppendLE<uint32_t>(b, size);
    AppendLE<int64_t>(b, price);
    return WrapBlock(b);
}

std::vector<uint8_t> MakeTrade(uint8_t type, uint8_t flags, uint64_t ts, std::string_view sym, uint32_t size,
                               int64_t price, int64_t trade_id) {
    std::vector<uint8_t> b = {type, flags};
    AppendLE<uint64_t>(b, ts);
    AppendSymbol(b, sym);
    AppendLE<uint32_t>(b, size);
    AppendLE<int64_t>(b, price);
    AppendLE<int64_t>(b, trade_id);
    return WrapBlock(b);
}

std::vector<uint8_t> MakeOfficialPrice(uint8_t price_type, uint64_t ts, std::string_view sym, int64_t price) {
    std::vector<uint8_t> b = {0x58, price_type};
    AppendLE<uint64_t>(b, ts);
    AppendSymbol(b, sym);
    AppendLE<int64_t>(b, price);
    return WrapBlock(b);
}

std::vector<uint8_t> MakeAdminBlock(uint8_t msg_type, uint16_t body_len = 16) {
    std::vector<uint8_t> b(body_len, 0x00);
    b[0] = msg_type;
    return WrapBlock(b);
}

std::vector<uint8_t> BuildDeepFrame(const std::vector<std::vector<uint8_t>>& blocks, uint64_t first_seq = 1) {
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
    AppendLE<uint64_t>(frame, first_seq);
    AppendLE<uint64_t>(frame, 1507200000000000000ULL);
    frame.insert(frame.end(), payload.begin(), payload.end());
    return frame;
}

void WriteSyntheticPcap(const fs::path& path, const std::vector<std::vector<uint8_t>>& frames) {
    std::vector<uint8_t> file;
    AppendLE<uint32_t>(file, 0xa1b2c3d4u);
    AppendLE<uint16_t>(file, 2);
    AppendLE<uint16_t>(file, 4);
    AppendLE<uint32_t>(file, 0);
    AppendLE<uint32_t>(file, 0);
    AppendLE<uint32_t>(file, 65535);
    AppendLE<uint32_t>(file, 1);
    for (const auto& f : frames) {
        AppendLE<uint32_t>(file, 1507200000u);
        AppendLE<uint32_t>(file, 0u);
        AppendLE<uint32_t>(file, static_cast<uint32_t>(f.size()));
        AppendLE<uint32_t>(file, static_cast<uint32_t>(f.size()));
        file.insert(file.end(), f.begin(), f.end());
    }
    std::ofstream out(path, std::ios::binary);
    ASSERT_TRUE(out.is_open());
    out.write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
}

struct BookL2RowData {
    uint64_t seq_num;
    uint64_t timestamp;
    std::string symbol;
    std::vector<PriceLevel> bids;
    std::vector<PriceLevel> asks;
    uint8_t session;
    bool operator==(const BookL2RowData&) const = default;
};

struct DeltaRowData {
    uint64_t seq_num;
    uint64_t timestamp;
    std::string symbol;
    uint8_t side;
    int64_t price;
    uint32_t size;
    uint8_t event_flags;
    uint8_t session;
    auto operator<=>(const DeltaRowData&) const = default;
};

struct TradeRowData {
    uint64_t seq_num;
    uint64_t timestamp;
    std::string symbol;
    uint32_t size;
    int64_t price;
    int64_t trade_id;
    uint8_t sale_condition_flags;
    uint8_t session;
    auto operator<=>(const TradeRowData&) const = default;
};

struct OfficialRowData {
    uint64_t seq_num;
    uint64_t timestamp;
    std::string symbol;
    uint8_t price_type;
    int64_t price;
    uint8_t session;
    auto operator<=>(const OfficialRowData&) const = default;
};

std::shared_ptr<arrow::Schema> ExpectedBookL2Schema(size_t depth) {
    arrow::FieldVector fields{
        arrow::field("seq_num", arrow::uint64()),
        arrow::field("timestamp", arrow::uint64()),
        arrow::field("symbol", arrow::utf8()),
    };
    for (size_t i = 0; i < depth; ++i)
        fields.push_back(arrow::field("bid_px_" + std::to_string(i), arrow::int64()));
    for (size_t i = 0; i < depth; ++i)
        fields.push_back(arrow::field("bid_sz_" + std::to_string(i), arrow::uint32()));
    for (size_t i = 0; i < depth; ++i)
        fields.push_back(arrow::field("ask_px_" + std::to_string(i), arrow::int64()));
    for (size_t i = 0; i < depth; ++i)
        fields.push_back(arrow::field("ask_sz_" + std::to_string(i), arrow::uint32()));
    fields.push_back(arrow::field("session", arrow::uint8()));
    return arrow::schema(std::move(fields));
}

std::shared_ptr<arrow::Schema> ExpectedDeltaSchema() {
    return arrow::schema({arrow::field("seq_num", arrow::uint64()), arrow::field("timestamp", arrow::uint64()),
                          arrow::field("symbol", arrow::utf8()), arrow::field("side", arrow::uint8()),
                          arrow::field("price", arrow::int64()), arrow::field("size", arrow::uint32()),
                          arrow::field("event_flags", arrow::uint8()), arrow::field("session", arrow::uint8())});
}

std::shared_ptr<arrow::Schema> ExpectedTradeSchema() {
    return arrow::schema({arrow::field("seq_num", arrow::uint64()), arrow::field("timestamp", arrow::uint64()),
                          arrow::field("symbol", arrow::utf8()), arrow::field("size", arrow::uint32()),
                          arrow::field("price", arrow::int64()), arrow::field("trade_id", arrow::int64()),
                          arrow::field("sale_condition_flags", arrow::uint8()),
                          arrow::field("session", arrow::uint8())});
}

std::shared_ptr<arrow::Schema> ExpectedOfficialSchema() {
    return arrow::schema({arrow::field("seq_num", arrow::uint64()), arrow::field("timestamp", arrow::uint64()),
                          arrow::field("symbol", arrow::utf8()), arrow::field("price_type", arrow::uint8()),
                          arrow::field("price", arrow::int64()), arrow::field("session", arrow::uint8())});
}

std::vector<fs::path> ListParquetFiles(const fs::path& dir) {
    std::vector<fs::path> paths;
    for (const auto& entry : fs::directory_iterator(dir)) {
        if (entry.path().extension() == ".parquet") paths.push_back(entry.path());
    }
    std::sort(paths.begin(), paths.end());
    return paths;
}

template <typename ArrayT>
const ArrayT& Col(const std::shared_ptr<arrow::Table>& t, int idx) {
    return static_cast<const ArrayT&>(*t->column(idx)->chunk(0));
}

std::vector<std::shared_ptr<arrow::Table>> ReadAndValidateShards(const fs::path& dir,
                                                                 const std::shared_ptr<arrow::Schema>& expected) {
    std::vector<std::shared_ptr<arrow::Table>> shards;
    for (const auto& path : ListParquetFiles(dir)) {
        auto infile = arrow::io::ReadableFile::Open(path.string()).ValueOrDie();
        auto reader = parquet::arrow::OpenFile(infile, arrow::default_memory_pool()).ValueOrDie();
        auto table = reader->ReadTable().ValueOrDie()->CombineChunks().ValueOrDie();
        EXPECT_TRUE(table->schema()->Equals(*expected, /*check_metadata=*/false))
            << path.filename() << "\nActual:\n"
            << table->schema()->ToString() << "\nExpected:\n"
            << expected->ToString();

        // Confirm `symbol` (col 2) uses RLE_DICTIONARY and `seq_num` (col 0) is strictly monotonic per shard.
        const auto meta = reader->parquet_reader()->metadata();
        EXPECT_GT(meta->num_row_groups(), 0);
        for (int rg = 0; rg < meta->num_row_groups(); ++rg) {
            const auto col = meta->RowGroup(rg)->ColumnChunk(2);
            EXPECT_TRUE(col->has_dictionary_page()) << path.filename();
            const auto& encs = col->encodings();
            EXPECT_NE(std::find(encs.begin(), encs.end(), parquet::Encoding::RLE_DICTIONARY), encs.end())
                << path.filename();
        }
        const auto& seqs = Col<arrow::UInt64Array>(table, 0);
        for (int64_t r = 1; r < seqs.length(); ++r) {
            EXPECT_GT(seqs.Value(r), seqs.Value(r - 1)) << path.filename() << " row " << r;
        }
        shards.push_back(std::move(table));
    }
    return shards;
}

std::vector<BookL2RowData> ReadBookL2Rows(const fs::path& dir, size_t depth) {
    std::vector<BookL2RowData> all;
    for (const auto& t : ReadAndValidateShards(dir, ExpectedBookL2Schema(depth))) {
        const int session_col = static_cast<int>(3 + 4 * depth);
        for (int64_t r = 0; r < t->num_rows(); ++r) {
            auto read_side = [&](int px_base, int sz_base) {
                std::vector<PriceLevel> levels;
                bool seen_null = false;
                for (size_t i = 0; i < depth; ++i) {
                    const auto& px = Col<arrow::Int64Array>(t, px_base + static_cast<int>(i));
                    const auto& sz = Col<arrow::UInt32Array>(t, sz_base + static_cast<int>(i));
                    EXPECT_EQ(px.IsNull(r), sz.IsNull(r));
                    if (px.IsNull(r)) {
                        seen_null = true;
                    } else {
                        EXPECT_FALSE(seen_null);
                        levels.push_back({px.Value(r), sz.Value(r)});
                    }
                }
                return levels;
            };
            all.push_back({Col<arrow::UInt64Array>(t, 0).Value(r), Col<arrow::UInt64Array>(t, 1).Value(r),
                           Col<arrow::StringArray>(t, 2).GetString(r), read_side(3, 3 + static_cast<int>(depth)),
                           read_side(3 + 2 * static_cast<int>(depth), 3 + 3 * static_cast<int>(depth)),
                           Col<arrow::UInt8Array>(t, session_col).Value(r)});
        }
    }
    std::ranges::sort(all, {}, &BookL2RowData::seq_num);
    return all;
}

std::vector<DeltaRowData> ReadDeltaRows(const fs::path& dir) {
    std::vector<DeltaRowData> all;
    for (const auto& t : ReadAndValidateShards(dir, ExpectedDeltaSchema())) {
        for (int64_t r = 0; r < t->num_rows(); ++r) {
            all.push_back({Col<arrow::UInt64Array>(t, 0).Value(r), Col<arrow::UInt64Array>(t, 1).Value(r),
                           Col<arrow::StringArray>(t, 2).GetString(r), Col<arrow::UInt8Array>(t, 3).Value(r),
                           Col<arrow::Int64Array>(t, 4).Value(r), Col<arrow::UInt32Array>(t, 5).Value(r),
                           Col<arrow::UInt8Array>(t, 6).Value(r), Col<arrow::UInt8Array>(t, 7).Value(r)});
        }
    }
    std::ranges::sort(all, {}, &DeltaRowData::seq_num);
    return all;
}

std::vector<TradeRowData> ReadTradeRows(const fs::path& dir) {
    std::vector<TradeRowData> all;
    for (const auto& t : ReadAndValidateShards(dir, ExpectedTradeSchema())) {
        for (int64_t r = 0; r < t->num_rows(); ++r) {
            all.push_back({Col<arrow::UInt64Array>(t, 0).Value(r), Col<arrow::UInt64Array>(t, 1).Value(r),
                           Col<arrow::StringArray>(t, 2).GetString(r), Col<arrow::UInt32Array>(t, 3).Value(r),
                           Col<arrow::Int64Array>(t, 4).Value(r), Col<arrow::Int64Array>(t, 5).Value(r),
                           Col<arrow::UInt8Array>(t, 6).Value(r), Col<arrow::UInt8Array>(t, 7).Value(r)});
        }
    }
    std::ranges::sort(all, {}, &TradeRowData::seq_num);
    return all;
}

std::vector<OfficialRowData> ReadOfficialRows(const fs::path& dir) {
    std::vector<OfficialRowData> all;
    for (const auto& t : ReadAndValidateShards(dir, ExpectedOfficialSchema())) {
        for (int64_t r = 0; r < t->num_rows(); ++r) {
            all.push_back({Col<arrow::UInt64Array>(t, 0).Value(r), Col<arrow::UInt64Array>(t, 1).Value(r),
                           Col<arrow::StringArray>(t, 2).GetString(r), Col<arrow::UInt8Array>(t, 3).Value(r),
                           Col<arrow::Int64Array>(t, 4).Value(r), Col<arrow::UInt8Array>(t, 5).Value(r)});
        }
    }
    std::ranges::sort(all, {}, &OfficialRowData::seq_num);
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
            int val = 0;
            const size_t start = pos;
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

void VerifyDeepShardMap(const fs::path& out_dir, const std::vector<std::string>& expected_tables) {
    const ShardMap shard_map = ParseShardMapJson(out_dir / "shard_map.json");
    ASSERT_EQ(shard_map.size(), expected_tables.size());
    std::map<std::string, int> global_sym_shard;
    for (const auto& table_name : expected_tables) {
        ASSERT_TRUE(shard_map.contains(table_name)) << table_name;
        const auto& mapped = shard_map.at(table_name);
        const std::string prefix = table_name + "_";
        std::map<int, std::set<std::string>> actual;
        for (const auto& path : ListParquetFiles(out_dir / table_name)) {
            const int shard_idx = std::stoi(path.stem().string().substr(prefix.size()));
            auto [table, rgs] = test_helpers::ReadParquet(path);
            EXPECT_GT(rgs, 0);
            EXPECT_GT(table->num_rows(), 0) << path;
            const auto sym_col = test_helpers::ColumnAs<arrow::StringArray>(*table, "symbol");
            for (int64_t r = 0; r < sym_col->length(); ++r) {
                const std::string sym = sym_col->GetString(r);
                ASSERT_TRUE(mapped.contains(sym)) << table_name << ": unmapped " << sym;
                EXPECT_EQ(mapped.at(sym), shard_idx) << table_name << ": shard mismatch for " << sym;
                actual[shard_idx].insert(sym);
            }
        }
        for (const auto& [sym, shard_idx] : mapped) {
            ASSERT_TRUE(actual.contains(shard_idx) && actual.at(shard_idx).contains(sym)) << table_name << ": " << sym;
            auto [it, inserted] = global_sym_shard.emplace(sym, shard_idx);
            if (!inserted) {
                EXPECT_EQ(it->second, shard_idx) << "cross-table shard mismatch for " << sym;
            }
        }
    }
}

int RunEasyiexBinary(const std::vector<std::string>& args, const fs::path& working_dir, std::string* stderr_out) {
    std::vector<std::string> argv_storage = {EASYIEX_MAIN_BIN};
    argv_storage.insert(argv_storage.end(), args.begin(), args.end());
    std::vector<char*> argv_ptrs;
    for (auto& a : argv_storage)
        argv_ptrs.push_back(a.data());
    argv_ptrs.push_back(nullptr);

    std::vector<std::string> env_storage;
    for (char** ep = environ; ep != nullptr && *ep != nullptr; ++ep)
        env_storage.emplace_back(*ep);
#if defined(__SANITIZE_THREAD__)
    const fs::path supp_path = working_dir / ".tsan_suppressions";
    std::ofstream(supp_path) << "race:libarrow.so\nrace:libparquet.so\n"
                             << "race:parquet::default_writer_properties\nrace:arrow::detail::Fingerprintable\n";
    auto upsert = [&](const std::string& key, const std::string& val, bool append_colon) {
        const std::string prefix = key + "=";
        for (auto& entry : env_storage) {
            if (entry.rfind(prefix, 0) == 0) {
                entry = (append_colon && entry.size() > prefix.size()) ? (entry + ":" + val) : (prefix + val);
                return;
            }
        }
        env_storage.push_back(prefix + val);
    };
    upsert("TSAN_OPTIONS", "suppressions=" + supp_path.string(), true);
    upsert("ARROW_DEFAULT_MEMORY_POOL", "system", false);
#endif
    std::vector<char*> envp_ptrs;
    for (auto& e : env_storage)
        envp_ptrs.push_back(e.data());
    envp_ptrs.push_back(nullptr);

    int err_pipe[2]{-1, -1};
    if (pipe(err_pipe) != 0) {
        ADD_FAILURE() << "pipe() failed";
        return -1;
    }
    const pid_t pid = fork();
    if (pid < 0) {
        close(err_pipe[0]);
        close(err_pipe[1]);
        ADD_FAILURE() << "fork() failed";
        return -1;
    }
    if (pid == 0) {
        close(err_pipe[0]);
        if (dup2(err_pipe[1], STDERR_FILENO) < 0) _exit(125);
        close(err_pipe[1]);
        if (chdir(working_dir.c_str()) != 0) _exit(126);
        execve(EASYIEX_MAIN_BIN, argv_ptrs.data(), envp_ptrs.data());
        _exit(127);
    }
    close(err_pipe[1]);
    char buf[4096];
    for (ssize_t n = 0; (n = read(err_pipe[0], buf, sizeof(buf))) > 0 || (n < 0 && errno == EINTR);) {
        if (n > 0 && stderr_out) stderr_out->append(buf, static_cast<size_t>(n));
    }
    close(err_pipe[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

}  // namespace

TEST(DeepE2ETest, FullPipelineBookL2DeltasTradesBreaksSeqNumAndShardMap) {
    test_helpers::TempDir tmp("deep_e2e_full");
    const fs::path pcap_path = tmp.path / "synthetic_deep.pcap";
    constexpr uint64_t kTs = 1507209000000000000ULL;

    // Frame 1 (seq 1..9): pre-market admin + regular start + coalesced AAPL book + trade + break + QQQ 0x00 only
    auto f1 = BuildDeepFrame(
        {
            MakeAdminBlock('D', 31),                                   // seq 1 (skipped admin)
            MakeTrade('T', 0x00, kTs + 1, "MSFT", 20, 3100000, 101),   // seq 2 (PreMarket)
            MakeSystemEvent('R', kTs + 2),                             // seq 3 (-> Regular)
            MakePriceLevel('8', 0x00, kTs + 3, "AAPL", 100, 1500000),  // seq 4 (coalesced)
            MakePriceLevel('8', 0x01, kTs + 4, "AAPL", 200, 1501000),  // seq 5 -> book_l2 #1 (bids desc)
            MakePriceLevel('5', 0x00, kTs + 5, "AAPL", 250, 1503000),  // seq 6 (coalesced worse ask)
            MakePriceLevel('5', 0x01, kTs + 6, "AAPL", 150, 1502000),  // seq 7 -> book_l2 #2 (asks asc)
            MakeTrade('T', 0x80, kTs + 7, "AAPL", 50, 1501500, 102),   // seq 8
            MakeTrade('B', 0x10, kTs + 8, "AAPL", 50, 1501500, 102),   // seq 9
            MakePriceLevel('8', 0x00, kTs + 9, "QQQ", 500, 3800000),   // seq 10 (0x00 only: delta, no book_l2)
        },
        /*first_seq=*/1);

    // Frame 2 (seq 11..19): deduped upsert + transient revert + level delete + official price + post-market trade
    auto f2 = BuildDeepFrame(
        {
            MakeAdminBlock('H', 22),                                    // seq 11 (skipped admin)
            MakePriceLevel('8', 0x01, kTs + 10, "AAPL", 200, 1501000),  // seq 12 (identical -> deduped)
            MakePriceLevel('8', 0x00, kTs + 11, "AAPL", 999, 1501000),  // seq 13 (transient 0x00)
            MakePriceLevel('8', 0x01, kTs + 12, "AAPL", 200, 1501000),  // seq 14 (reverted -> deduped)
            MakePriceLevel('8', 0x01, kTs + 13, "AAPL", 0, 1501000),    // seq 15 (delete best bid -> book_l2 #3)
            MakeOfficialPrice('Q', kTs + 14, "BRK.B", 412500000),       // seq 16
            MakeSystemEvent('M', kTs + 15),                             // seq 17 (-> PostMarket)
            MakePriceLevel('5', 0x01, kTs + 16, "SPY", 300, 4505000),   // seq 18 -> book_l2 #4
            MakeTrade('T', 0x01, kTs + 17, "SPY", 10, 4505000, 103),    // seq 19
        },
        /*first_seq=*/11);
    WriteSyntheticPcap(pcap_path, {f1, f2});

    const std::vector<BookL2RowData> exp_book = {
        {5, kTs + 4, "AAPL", {{1501000, 200}, {1500000, 100}}, {}, kSessionRegular},
        {7, kTs + 6, "AAPL", {{1501000, 200}, {1500000, 100}}, {{1502000, 150}, {1503000, 250}}, kSessionRegular},
        {15, kTs + 13, "AAPL", {{1500000, 100}}, {{1502000, 150}, {1503000, 250}}, kSessionRegular},
        {18, kTs + 16, "SPY", {}, {{4505000, 300}}, kSessionPostMarket},
    };
    const std::vector<DeltaRowData> exp_deltas = {
        {4, kTs + 3, "AAPL", 0, 1500000, 100, 0x00, kSessionRegular},
        {5, kTs + 4, "AAPL", 0, 1501000, 200, 0x01, kSessionRegular},
        {6, kTs + 5, "AAPL", 1, 1503000, 250, 0x00, kSessionRegular},
        {7, kTs + 6, "AAPL", 1, 1502000, 150, 0x01, kSessionRegular},
        {10, kTs + 9, "QQQ", 0, 3800000, 500, 0x00, kSessionRegular},
        {12, kTs + 10, "AAPL", 0, 1501000, 200, 0x01, kSessionRegular},
        {13, kTs + 11, "AAPL", 0, 1501000, 999, 0x00, kSessionRegular},
        {14, kTs + 12, "AAPL", 0, 1501000, 200, 0x01, kSessionRegular},
        {15, kTs + 13, "AAPL", 0, 1501000, 0, 0x01, kSessionRegular},
        {18, kTs + 16, "SPY", 1, 4505000, 300, 0x01, kSessionPostMarket},
    };
    const std::vector<TradeRowData> exp_trades = {
        {2, kTs + 1, "MSFT", 20, 3100000, 101, 0x00, kSessionPreMarket},
        {8, kTs + 7, "AAPL", 50, 1501500, 102, 0x80, kSessionRegular},
        {19, kTs + 17, "SPY", 10, 4505000, 103, 0x01, kSessionPostMarket},
    };
    const std::vector<TradeRowData> exp_breaks = {
        {9, kTs + 8, "AAPL", 50, 1501500, 102, 0x10, kSessionRegular},
    };
    const std::vector<OfficialRowData> exp_official = {
        {16, kTs + 14, "BRK.B", 'Q', 412500000, kSessionRegular},
    };

    auto verify_output = [&](const fs::path& out_dir) {
        EXPECT_FALSE(fs::exists(out_dir / "quotes"));
        const auto book = ReadBookL2Rows(out_dir / "book_l2", 10);
        const auto deltas = ReadDeltaRows(out_dir / "price_level_updates");
        const auto trades = ReadTradeRows(out_dir / "trades");
        const auto breaks = ReadTradeRows(out_dir / "breaks");
        const auto official = ReadOfficialRows(out_dir / "official_prices");
        EXPECT_EQ(book, exp_book);
        EXPECT_EQ(deltas, exp_deltas);
        EXPECT_EQ(trades, exp_trades);
        EXPECT_EQ(breaks, exp_breaks);
        EXPECT_EQ(official, exp_official);

        // Global monotonic uniqueness of seq_num across wire-event tables, and book_l2 subset of 0x01 deltas.
        std::set<uint64_t> all_seqs;
        std::set<uint64_t> complete_delta_seqs;
        for (const auto& d : deltas) {
            EXPECT_TRUE(all_seqs.insert(d.seq_num).second);
            if (d.event_flags == 0x01) complete_delta_seqs.insert(d.seq_num);
        }
        for (const auto& t : trades)
            EXPECT_TRUE(all_seqs.insert(t.seq_num).second);
        for (const auto& b : breaks)
            EXPECT_TRUE(all_seqs.insert(b.seq_num).second);
        for (const auto& o : official)
            EXPECT_TRUE(all_seqs.insert(o.seq_num).second);
        for (const auto& row : book)
            EXPECT_TRUE(complete_delta_seqs.contains(row.seq_num));

        VerifyDeepShardMap(out_dir, {"trades", "breaks", "official_prices", "price_level_updates", "book_l2"});
        const ShardMap sm = ParseShardMapJson(out_dir / "shard_map.json");
        EXPECT_TRUE(sm.at("price_level_updates").contains("QQQ"));
        EXPECT_FALSE(sm.at("book_l2").contains("QQQ"));
    };

    // 1. Direct DeepProcessor pipeline
    DeepProcessor proc(pcap_path.string(), (tmp.path / "proc_out").string());
    proc.InitialPass();
    EXPECT_EQ(proc.SeqNum(), 19u);
    EXPECT_EQ(proc.TruncatedMessageCount(), 0u);
    verify_output(tmp.path / "proc_out" / "synthetic_deep");

    // 2. Full easyiex CLI binary pipeline (auto-detected via 0x8004)
    std::string stderr_out;
    EXPECT_EQ(RunEasyiexBinary({pcap_path.string()}, tmp.path, &stderr_out), 0) << stderr_out;
    EXPECT_TRUE(stderr_out.empty()) << stderr_out;
    verify_output(tmp.path / "output" / "synthetic_deep");
}

TEST(DeepE2ETest, CliBookDepthOverrideZeroAndNoDeltasFlags) {
    test_helpers::TempDir tmp("deep_e2e_flags");
    const fs::path pcap_path = tmp.path / "depth_flags.pcap";
    constexpr uint64_t kTs = 1507209100000000000ULL;

    auto frame = BuildDeepFrame({
        MakeSystemEvent('R', kTs),                               // seq 1
        MakePriceLevel('8', 0x00, kTs + 1, "AAPL", 100, 10000),  // seq 2
        MakePriceLevel('8', 0x01, kTs + 2, "AAPL", 200, 10100),  // seq 3 -> top-2: [10100, 10000]
        MakePriceLevel('8', 0x01, kTs + 3, "AAPL", 300, 9900),   // seq 4 -> below top-2 (deduped at depth=2)
        MakePriceLevel('8', 0x01, kTs + 4, "AAPL", 350, 9900),   // seq 5 -> below top-2 (deduped at depth=2)
        MakePriceLevel('5', 0x01, kTs + 5, "AAPL", 50, 10200),   // seq 6 -> ask added
        MakePriceLevel('8', 0x01, kTs + 6, "AAPL", 0, 10100),    // seq 7 -> promotes 9900 into top-2
        MakeTrade('T', 0x00, kTs + 7, "AAPL", 25, 10150, 501),   // seq 8
        MakeTrade('B', 0x00, kTs + 8, "AAPL", 25, 10150, 501),   // seq 9
    });
    WriteSyntheticPcap(pcap_path, {frame});

    const std::vector<BookL2RowData> exp_depth2 = {
        {3, kTs + 2, "AAPL", {{10100, 200}, {10000, 100}}, {}, kSessionRegular},
        {6, kTs + 5, "AAPL", {{10100, 200}, {10000, 100}}, {{10200, 50}}, kSessionRegular},
        {7, kTs + 6, "AAPL", {{10000, 100}, {9900, 350}}, {{10200, 50}}, kSessionRegular},
    };
    const fs::path out_dir = tmp.path / "output" / "depth_flags";

    // --book-depth 2: exact 12-column schema, depth-2 dedup, lossless 6 deltas
    std::string err;
    EXPECT_EQ(RunEasyiexBinary({"--book-depth", "2", pcap_path.string()}, tmp.path, &err), 0) << err;
    EXPECT_EQ(ReadBookL2Rows(out_dir / "book_l2", 2), exp_depth2);
    EXPECT_EQ(ReadDeltaRows(out_dir / "price_level_updates").size(), 6u);
    VerifyDeepShardMap(out_dir, {"trades", "breaks", "official_prices", "price_level_updates", "book_l2"});

    // --book-depth 0: disables book_l2 directory and shard_map entry, preserves deltas & trades/breaks
    fs::remove_all(tmp.path / "output");
    EXPECT_EQ(RunEasyiexBinary({"--book-depth=0", pcap_path.string()}, tmp.path, &err), 0) << err;
    EXPECT_FALSE(fs::exists(out_dir / "book_l2"));
    EXPECT_EQ(ReadDeltaRows(out_dir / "price_level_updates").size(), 6u);
    EXPECT_EQ(ReadTradeRows(out_dir / "trades").size(), 1u);
    EXPECT_EQ(ReadTradeRows(out_dir / "breaks").size(), 1u);
    VerifyDeepShardMap(out_dir, {"trades", "breaks", "official_prices", "price_level_updates"});

    // --no-deltas with --book-depth 2: disables price_level_updates, preserves book_l2 & trades/breaks
    fs::remove_all(tmp.path / "output");
    EXPECT_EQ(RunEasyiexBinary({"--no-deltas", "--book-depth", "2", pcap_path.string()}, tmp.path, &err), 0) << err;
    EXPECT_FALSE(fs::exists(out_dir / "price_level_updates"));
    EXPECT_EQ(ReadBookL2Rows(out_dir / "book_l2", 2), exp_depth2);
    VerifyDeepShardMap(out_dir, {"trades", "breaks", "official_prices", "book_l2"});

    // --book-depth 0 --no-deltas: disables both L2 tables, preserves trades & breaks
    fs::remove_all(tmp.path / "output");
    EXPECT_EQ(RunEasyiexBinary({"--book-depth", "0", "--no-deltas", pcap_path.string()}, tmp.path, &err), 0) << err;
    EXPECT_FALSE(fs::exists(out_dir / "book_l2"));
    EXPECT_FALSE(fs::exists(out_dir / "price_level_updates"));
    EXPECT_EQ(ReadTradeRows(out_dir / "trades").size(), 1u);
    EXPECT_EQ(ReadTradeRows(out_dir / "breaks").size(), 1u);
    VerifyDeepShardMap(out_dir, {"trades", "breaks", "official_prices"});
}

TEST(DeepE2ETest, MidDayStartAndMissingLevelDeletesWithoutUb) {
    test_helpers::TempDir tmp("deep_e2e_midday");
    const fs::path pcap_path = tmp.path / "midday.pcap";
    constexpr uint64_t kU64Max = std::numeric_limits<uint64_t>::max();
    constexpr uint32_t kU32Max = std::numeric_limits<uint32_t>::max();
    constexpr int64_t kI64Min = std::numeric_limits<int64_t>::min();
    constexpr int64_t kI64Max = std::numeric_limits<int64_t>::max();

    // No leading SystemEvent (mid-day capture), starting with size==0 deletes on empty books + extreme values
    auto frame = BuildDeepFrame({
        MakePriceLevel('8', 0x01, 100, "AAPL", 0, 1500000),            // seq 1: delete missing bid on empty book
        MakePriceLevel('5', 0x01, 101, "AAPL", 0, 1501000),            // seq 2: delete missing ask on empty book
        MakePriceLevel('8', 0x01, 102, "ABCDEFGH", kU32Max, kI64Min),  // seq 3: populate bid with extreme values
        MakePriceLevel('5', 0x01, 103, "ABCDEFGH", 0, kI64Max),        // seq 4: delete missing ask (no top-K change)
        MakePriceLevel('8', 0x01, 104, "ABCDEFGH", 0, kI64Min),        // seq 5: clear book back to empty
        MakePriceLevel('8', 0x01, kU64Max, "ABCDEFGH", 0, kI64Min),    // seq 6: repeat delete on empty (deduped)
        MakeSystemEvent('R', 200),                                     // seq 7: mid-stream session transition
        MakePriceLevel('5', 0x01, 201, "SPY", 50, 4502000),            // seq 8: post-transition level
    });
    WriteSyntheticPcap(pcap_path, {frame});

    const std::vector<BookL2RowData> exp_book = {
        {3, 102, "ABCDEFGH", {{kI64Min, kU32Max}}, {}, kSessionPreMarket},
        {5, 104, "ABCDEFGH", {}, {}, kSessionPreMarket},
        {8, 201, "SPY", {}, {{4502000, 50}}, kSessionRegular},
    };
    const std::vector<DeltaRowData> exp_deltas = {
        {1, 100, "AAPL", 0, 1500000, 0, 0x01, kSessionPreMarket},
        {2, 101, "AAPL", 1, 1501000, 0, 0x01, kSessionPreMarket},
        {3, 102, "ABCDEFGH", 0, kI64Min, kU32Max, 0x01, kSessionPreMarket},
        {4, 103, "ABCDEFGH", 1, kI64Max, 0, 0x01, kSessionPreMarket},
        {5, 104, "ABCDEFGH", 0, kI64Min, 0, 0x01, kSessionPreMarket},
        {6, kU64Max, "ABCDEFGH", 0, kI64Min, 0, 0x01, kSessionPreMarket},
        {8, 201, "SPY", 1, 4502000, 50, 0x01, kSessionRegular},
    };

    // Run through DeepProcessor directly
    DeepProcessor proc(pcap_path.string(), (tmp.path / "proc_out").string(), DeepOptions{.book_depth = 3});
    proc.InitialPass();
    EXPECT_EQ(ReadBookL2Rows(tmp.path / "proc_out" / "midday" / "book_l2", 3), exp_book);
    EXPECT_EQ(ReadDeltaRows(tmp.path / "proc_out" / "midday" / "price_level_updates"), exp_deltas);
    VerifyDeepShardMap(tmp.path / "proc_out" / "midday",
                       {"trades", "breaks", "official_prices", "price_level_updates", "book_l2"});

    // Run through easyiex binary with explicit --feed deep --book-depth 3
    std::string err;
    EXPECT_EQ(RunEasyiexBinary({"--feed", "deep", "--book-depth", "3", pcap_path.string()}, tmp.path, &err), 0) << err;
    EXPECT_TRUE(err.empty()) << err;
    const fs::path cli_out = tmp.path / "output" / "midday";
    EXPECT_EQ(ReadBookL2Rows(cli_out / "book_l2", 3), exp_book);
    EXPECT_EQ(ReadDeltaRows(cli_out / "price_level_updates"), exp_deltas);
    VerifyDeepShardMap(cli_out, {"trades", "breaks", "official_prices", "price_level_updates", "book_l2"});
    const ShardMap sm = ParseShardMapJson(cli_out / "shard_map.json");
    EXPECT_TRUE(sm.at("price_level_updates").contains("AAPL"));
    EXPECT_FALSE(sm.at("book_l2").contains("AAPL"));
}
