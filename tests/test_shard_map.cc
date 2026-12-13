#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "processors/tops_processor.h"
#include "test_parquet_helpers.h"

namespace {

namespace fs = std::filesystem;
using ShardMap = std::map<std::string, std::map<std::string, int>>;

struct ScopedWorkDir {
    test_helpers::TempDir tmp;
    fs::path orig_cwd;
    explicit ScopedWorkDir(const std::string& name) : tmp(name), orig_cwd(fs::current_path()) {
        fs::current_path(tmp.path);
    }
    ~ScopedWorkDir() {
        std::error_code ec;
        fs::current_path(orig_cwd, ec);
    }
};

void PutLE(std::vector<uint8_t>& buf, size_t off, uint64_t v, int bytes) {
    for (int i = 0; i < bytes; ++i)
        buf[off + i] = static_cast<uint8_t>((v >> (8 * i)) & 0xFF);
}

std::vector<uint8_t> MakeMsg(uint8_t type, uint16_t body_len, uint8_t flag, uint64_t ts, std::string_view sym = {}) {
    std::vector<uint8_t> m(2 + body_len, 0x00);
    PutLE(m, 0, body_len, 2);
    m[2] = type;
    m[3] = flag;
    PutLE(m, 4, ts, 8);
    if (body_len >= 18) {
        for (size_t i = 0; i < 8; ++i)
            m[12 + i] = static_cast<uint8_t>(i < sym.size() ? sym[i] : ' ');
    }
    return m;
}

void WritePcap(const fs::path& path, const std::vector<std::vector<uint8_t>>& blocks) {
    std::vector<uint8_t> payload;
    for (const auto& b : blocks)
        payload.insert(payload.end(), b.begin(), b.end());

    std::vector<uint8_t> frame(14 + 20 + 8 + 40, 0x00);
    frame[14] = 0x45;    // IPv4 IHL=5
    frame[14 + 9] = 17;  // UDP
    frame[42] = 1;       // IEX-TP version
    PutLE(frame, 44, 0x8003, 2);
    PutLE(frame, 46, 1, 4);
    PutLE(frame, 50, 1, 4);
    PutLE(frame, 54, payload.size(), 2);
    PutLE(frame, 56, blocks.size(), 2);
    PutLE(frame, 66, 1, 8);
    PutLE(frame, 74, 1507200000000000000ULL, 8);
    frame.insert(frame.end(), payload.begin(), payload.end());

    std::vector<uint8_t> file(24 + 16, 0x00);
    PutLE(file, 0, 0xa1b2c3d4u, 4);
    PutLE(file, 4, 2, 2);
    PutLE(file, 6, 4, 2);
    PutLE(file, 16, 65535, 4);
    PutLE(file, 20, 1, 4);
    PutLE(file, 24, 1507200000u, 4);
    PutLE(file, 32, frame.size(), 4);
    PutLE(file, 36, frame.size(), 4);
    file.insert(file.end(), frame.begin(), frame.end());

    std::ofstream out(path, std::ios::binary);
    ASSERT_TRUE(out.is_open());
    out.write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
}

struct StrictShardMapParser {
    std::string_view s;
    size_t pos = 0;

    void SkipWs() {
        while (pos < s.size() && std::string_view(" \t\r\n").find(s[pos]) != std::string_view::npos)
            ++pos;
    }
    void Expect(char ch) {
        SkipWs();
        if (pos >= s.size() || s[pos] != ch) throw std::runtime_error(std::string("Expected '") + ch + "'");
        ++pos;
    }
    std::string ParseString() {
        static constexpr std::string_view kEscIn = "\"\\/bfnrt";
        static constexpr std::string_view kEscOut = "\"\\/\b\f\n\r\t";
        Expect('"');
        std::string out;
        while (pos < s.size()) {
            const auto c = static_cast<unsigned char>(s[pos++]);
            if (c == '"') return out;
            if (c < 0x20 || c >= 0x7f) throw std::runtime_error("Unescaped control or non-ASCII byte in JSON string");
            if (c != '\\') {
                out.push_back(static_cast<char>(c));
                continue;
            }
            if (pos >= s.size()) throw std::runtime_error("Truncated escape");
            const char esc = s[pos++];
            if (const size_t idx = kEscIn.find(esc); idx != std::string_view::npos) {
                out.push_back(kEscOut[idx]);
            } else if (esc == 'u' && pos + 4 <= s.size()) {
                uint32_t cp = 0;
                for (int i = 0; i < 4; ++i) {
                    const char h = s[pos++];
                    const uint32_t d = (h >= '0' && h <= '9')   ? static_cast<uint32_t>(h - '0')
                                       : (h >= 'a' && h <= 'f') ? static_cast<uint32_t>(h - 'a' + 10)
                                       : (h >= 'A' && h <= 'F') ? static_cast<uint32_t>(h - 'A' + 10)
                                                                : 16u;
                    if (d == 16u) throw std::runtime_error("Invalid hex in \\u escape");
                    cp = (cp << 4) | d;
                }
                if (cp > 0xff) throw std::runtime_error("Unexpected \\u escape above 0x00ff");
                out.push_back(static_cast<char>(cp));
            } else {
                throw std::runtime_error("Invalid escape sequence");
            }
        }
        throw std::runtime_error("Unterminated string");
    }
    int ParseInt() {
        SkipWs();
        if (pos >= s.size() || s[pos] < '0' || s[pos] > '9') throw std::runtime_error("Expected integer");
        if (s[pos] == '0' && pos + 1 < s.size() && s[pos + 1] >= '0' && s[pos + 1] <= '9')
            throw std::runtime_error("Leading zero in integer");
        int val = 0;
        while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9')
            val = val * 10 + (s[pos++] - '0');
        return val;
    }
    template <typename Fn>
    void ParseObject(Fn&& on_entry) {
        Expect('{');
        SkipWs();
        for (bool first = true; pos < s.size() && s[pos] != '}'; first = false) {
            if (!first) Expect(',');
            std::string key = ParseString();
            Expect(':');
            on_entry(std::move(key));
            SkipWs();
        }
        Expect('}');
    }
    ShardMap Parse() {
        ShardMap result;
        ParseObject([&](std::string table) {
            std::map<std::string, int> entries;
            ParseObject([&](std::string sym) {
                if (!entries.emplace(std::move(sym), ParseInt()).second)
                    throw std::runtime_error("Duplicate symbol key");
            });
            if (!result.emplace(std::move(table), std::move(entries)).second)
                throw std::runtime_error("Duplicate table key");
        });
        SkipWs();
        if (pos != s.size()) throw std::runtime_error("Trailing data after JSON");
        return result;
    }
};

std::string ReadFile(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) throw std::runtime_error("Failed to open: " + path.string());
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void VerifyTableMatchesParquet(const fs::path& out_dir, const std::string& table,
                               const std::map<std::string, int>& mapped, const std::set<std::string>& expected_syms) {
    EXPECT_EQ(mapped.size(), expected_syms.size()) << table;
    for (const auto& sym : expected_syms)
        EXPECT_TRUE(mapped.contains(sym)) << table;

    const std::string prefix = table + "_";
    std::map<int, std::set<std::string>> shard_syms;
    for (const auto& entry : fs::directory_iterator(out_dir / table)) {
        if (entry.path().extension() != ".parquet") continue;
        const std::string stem = entry.path().stem().string();
        ASSERT_TRUE(stem.starts_with(prefix)) << stem;
        const int shard_idx = std::stoi(stem.substr(prefix.size()));
        auto [arrow_table, rgs] = test_helpers::ReadParquet(entry.path());
        EXPECT_GT(rgs, 0);
        auto sym_col = test_helpers::ColumnAs<arrow::StringArray>(*arrow_table, "symbol");
        for (int64_t r = 0; r < sym_col->length(); ++r) {
            const std::string sym = sym_col->GetString(r);
            ASSERT_TRUE(mapped.contains(sym)) << "Unmapped symbol in " << entry.path();
            EXPECT_EQ(mapped.at(sym), shard_idx) << "Wrong shard for symbol in " << entry.path();
            shard_syms[shard_idx].insert(sym);
        }
    }
    if (expected_syms.empty()) {
        EXPECT_TRUE(shard_syms.empty()) << table;
        return;
    }
    for (const auto& [sym, shard_idx] : mapped) {
        ASSERT_TRUE(shard_syms.contains(shard_idx)) << table << " missing shard " << shard_idx;
        EXPECT_TRUE(shard_syms.at(shard_idx).contains(sym)) << table << " shard " << shard_idx << " missing symbol";
    }
}

void VerifyAllTables(const fs::path& out_dir, const ShardMap& parsed, const std::set<std::string>& quotes,
                     const std::set<std::string>& trades, const std::set<std::string>& breaks,
                     const std::set<std::string>& official) {
    ASSERT_EQ(parsed.size(), 4u);
    for (const auto& [name, syms] : std::vector<std::pair<std::string, const std::set<std::string>*>>{
             {"quotes", &quotes}, {"trades", &trades}, {"breaks", &breaks}, {"official_prices", &official}}) {
        ASSERT_TRUE(parsed.contains(name)) << name;
        VerifyTableMatchesParquet(out_dir, name, parsed.at(name), *syms);
    }
}

}  // namespace

TEST(ShardMapTest, MultiSymbolAllTablesMatchParquetShards) {
    ScopedWorkDir wd("shard_map_multi");
    const fs::path pcap = wd.tmp.path / "multi_sym.pcap";
    const std::vector<std::string> syms{"AAPL", "MSFT", "GOOG", "NVDA", "SPY", "QQQ", "IWM", "DIA", "META", "TSLA"};

    std::vector<std::vector<uint8_t>> blocks{MakeMsg(0x53, 10, 0x52, 1000)};
    uint64_t ts = 1001;
    for (const auto& s : syms) {
        blocks.push_back(MakeMsg(0x51, 42, 0x00, ts++, s));
        blocks.push_back(MakeMsg(0x54, 38, 0x00, ts++, s));
        blocks.push_back(MakeMsg(0x42, 38, 0x00, ts++, s));
        blocks.push_back(MakeMsg(0x58, 26, 0x51, ts++, s));
    }
    blocks.push_back(MakeMsg(0x51, 42, 0x00, ts++, "AAPL"));  // duplicate symbol should appear once
    WritePcap(pcap, blocks);

    TopsProcessor(pcap.string()).InitialPass();

    const fs::path out_dir = wd.tmp.path / "output" / "multi_sym";
    const ShardMap parsed = StrictShardMapParser{ReadFile(out_dir / "shard_map.json")}.Parse();
    const std::set<std::string> expected(syms.begin(), syms.end());
    VerifyAllTables(out_dir, parsed, expected, expected, expected, expected);
}

TEST(ShardMapTest, EmptyTablesEmitValidEmptyObjects) {
    ScopedWorkDir wd("shard_map_empty");

    const fs::path partial_pcap = wd.tmp.path / "partial.pcap";
    WritePcap(partial_pcap, {MakeMsg(0x53, 10, 0x52, 1000), MakeMsg(0x51, 42, 0x00, 1001, "AAPL"),
                             MakeMsg(0x51, 42, 0x00, 1002, "SPY")});
    TopsProcessor(partial_pcap.string()).InitialPass();
    const fs::path partial_out = wd.tmp.path / "output" / "partial";
    VerifyAllTables(partial_out, StrictShardMapParser{ReadFile(partial_out / "shard_map.json")}.Parse(),
                    {"AAPL", "SPY"}, {}, {}, {});

    const fs::path empty_pcap = wd.tmp.path / "all_empty.pcap";
    WritePcap(empty_pcap, {MakeMsg(0x53, 10, 0x52, 2000)});
    TopsProcessor(empty_pcap.string()).InitialPass();
    const fs::path empty_out = wd.tmp.path / "output" / "all_empty";
    VerifyAllTables(empty_out, StrictShardMapParser{ReadFile(empty_out / "shard_map.json")}.Parse(), {}, {}, {}, {});
}

TEST(ShardMapTest, SpecialCharacterSymbolsAreEscapedAndMatchParquet) {
    ScopedWorkDir wd("shard_map_escape");
    const fs::path pcap = wd.tmp.path / "special_syms.pcap";

    const std::string sym_quote_bs = "A\"B\\C";
    const std::string sym_named_ctrl = "\b\f\n\r\t";
    const std::string sym_raw_ctrl("X\x01\x1f\0\x7f", 5);
    const std::string sym_high_bytes("Y\x80\xfe\xff", 4);
    const std::string sym_blank;

    WritePcap(pcap, {MakeMsg(0x53, 10, 0x52, 1000), MakeMsg(0x51, 42, 0x00, 1001, sym_quote_bs),
                     MakeMsg(0x51, 42, 0x00, 1002, sym_blank), MakeMsg(0x51, 42, 0x00, 1003, sym_high_bytes),
                     MakeMsg(0x54, 38, 0x00, 1004, sym_named_ctrl), MakeMsg(0x42, 38, 0x00, 1005, sym_raw_ctrl),
                     MakeMsg(0x58, 26, 0x51, 1006, sym_quote_bs), MakeMsg(0x58, 26, 0x51, 1007, sym_raw_ctrl),
                     MakeMsg(0x58, 26, 0x51, 1008, sym_high_bytes)});
    TopsProcessor(pcap.string()).InitialPass();

    const fs::path out_dir = wd.tmp.path / "output" / "special_syms";
    const std::string raw_json = ReadFile(out_dir / "shard_map.json");
    EXPECT_NE(raw_json.find("A\\\"B\\\\C"), std::string::npos);
    EXPECT_NE(raw_json.find("\\b\\f\\n\\r\\t"), std::string::npos);
    EXPECT_NE(raw_json.find("X\\u0001\\u001f\\u0000\\u007f"), std::string::npos);
    EXPECT_NE(raw_json.find("Y\\u0080\\u00fe\\u00ff"), std::string::npos);

    VerifyAllTables(out_dir, StrictShardMapParser{raw_json}.Parse(), {sym_quote_bs, sym_blank, sym_high_bytes},
                    {sym_named_ctrl}, {sym_raw_ctrl}, {sym_quote_bs, sym_raw_ctrl, sym_high_bytes});
}
