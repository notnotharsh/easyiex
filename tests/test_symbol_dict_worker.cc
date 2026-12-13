#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <limits>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "processors/tops_workers/symbol_dict_worker.h"

struct StubBuilder {
    StubBuilder(const std::vector<std::string>&, const std::string& path) : filename(path) {}
    void Close() { closed = true; }
    std::string filename;
    bool closed = false;
};

class TestWorker : public SymbolDictWorker<StubBuilder> {
public:
    explicit TestWorker(int shard_idx = 0, const std::string& prefix = "/tmp/stub_")
        : SymbolDictWorker(shard_idx, prefix) {}
    uint16_t Resolve(int64_t raw) { return ResolveSymbol(raw); }
    const StubBuilder& Builder() const { return builder_; }
};

int64_t EncodeTicker(const char* s) {
    uint64_t raw = 0;
    for (int i = 0; i < 8; ++i)
        raw |= static_cast<uint64_t>(static_cast<uint8_t>(s[i])) << (8 * i);
    return static_cast<int64_t>(raw);
}

TEST(ResolveSymbol, FirstSymbolGetsIdZero) {
    TestWorker w;
    const char* s = "AAPL    ";
    int64_t raw = 0;
    for (int i = 0; i < 8; i++)
        raw |= (static_cast<int64_t>(static_cast<uint8_t>(s[i])) << (8 * i));

    EXPECT_EQ(w.Resolve(raw), 0);
}

TEST(ResolveSymbol, SameSymbolReturnsSameId) {
    TestWorker w;
    const char* s = "AAPL    ";
    int64_t raw = 0;
    for (int i = 0; i < 8; i++)
        raw |= (static_cast<int64_t>(static_cast<uint8_t>(s[i])) << (8 * i));

    uint16_t first = w.Resolve(raw);
    uint16_t second = w.Resolve(raw);
    EXPECT_EQ(first, second);
}

TEST(ResolveSymbol, DifferentSymbolsGetDifferentIds) {
    TestWorker w;
    auto encode = [](const char* s) {
        int64_t raw = 0;
        for (int i = 0; i < 8; i++)
            raw |= (static_cast<int64_t>(static_cast<uint8_t>(s[i])) << (8 * i));
        return raw;
    };

    uint16_t id_aapl = w.Resolve(encode("AAPL    "));
    uint16_t id_spy = w.Resolve(encode("SPY     "));
    uint16_t id_tsla = w.Resolve(encode("TSLA    "));

    EXPECT_NE(id_aapl, id_spy);
    EXPECT_NE(id_aapl, id_tsla);
    EXPECT_NE(id_spy, id_tsla);
}

TEST(ResolveSymbol, IdsAreSequential) {
    TestWorker w;
    auto encode = [](const char* s) {
        int64_t raw = 0;
        for (int i = 0; i < 8; i++)
            raw |= (static_cast<int64_t>(static_cast<uint8_t>(s[i])) << (8 * i));
        return raw;
    };

    EXPECT_EQ(w.Resolve(encode("AAPL    ")), 0);
    EXPECT_EQ(w.Resolve(encode("SPY     ")), 1);
    EXPECT_EQ(w.Resolve(encode("TSLA    ")), 2);
}

TEST(SymbolDictWorkerTest, SymbolsOrderingPaddingAndLifecycle) {
    TestWorker w(7, "/tmp/quotes_");
    EXPECT_EQ(w.Builder().filename, "/tmp/quotes_7.parquet");
    EXPECT_TRUE(w.Symbols().empty());
    EXPECT_EQ(w.Resolve(EncodeTicker("MSFT    ")), 0);
    EXPECT_EQ(w.Resolve(EncodeTicker("        ")), 1);
    EXPECT_EQ(w.Resolve(EncodeTicker("  AB    ")), 2);
    EXPECT_EQ(w.Resolve(EncodeTicker("ABCDEFGH")), 3);
    EXPECT_EQ(w.Resolve(EncodeTicker("        ")), 1);
    EXPECT_EQ(w.Symbols(), (std::vector<std::string>{"MSFT", "", "  AB", "ABCDEFGH"}));
    EXPECT_FALSE(w.Builder().closed);
    w.Close();
    EXPECT_TRUE(w.Builder().closed);
}

TEST(SymbolDictWorkerTest, ThrowsOnUint16DictionaryOverflow) {
    auto make_sym = [](uint32_t idx) {
        char buf[8] = {' ', ' ', ' ', ' ', ' ', ' ', ' ', ' '};
        for (int i = 0; i < 4; ++i)
            buf[i] = static_cast<char>('A' + ((idx >> (4 * i)) & 0xF));
        return EncodeTicker(buf);
    };

    TestWorker w;
    constexpr uint32_t kMaxSymbols = std::numeric_limits<uint16_t>::max();
    for (uint32_t i = 0; i < kMaxSymbols; ++i) {
        ASSERT_EQ(w.Resolve(make_sym(i)), static_cast<uint16_t>(i));
    }
    EXPECT_EQ(w.Symbols().size(), kMaxSymbols);
    EXPECT_EQ(w.Resolve(make_sym(0)), 0);
    EXPECT_EQ(w.Resolve(make_sym(kMaxSymbols - 1)), static_cast<uint16_t>(kMaxSymbols - 1));

    try {
        w.Resolve(make_sym(kMaxSymbols));
        FAIL() << "Expected std::runtime_error on symbol dictionary overflow";
    } catch (const std::runtime_error& e) {
        EXPECT_STREQ(e.what(), "symbol dictionary overflow");
    }
    EXPECT_EQ(w.Symbols().size(), kMaxSymbols);

    // Overflow must not mutate state: existing symbols still resolve and another distinct symbol still throws.
    EXPECT_EQ(w.Resolve(make_sym(42)), 42);
    EXPECT_THROW(w.Resolve(EncodeTicker("        ")), std::runtime_error);
    EXPECT_THROW(w.Resolve(int64_t{0}), std::runtime_error);
    EXPECT_THROW(w.Resolve(std::numeric_limits<int64_t>::min()), std::runtime_error);
    EXPECT_EQ(w.Symbols().size(), kMaxSymbols);
}

namespace {

int64_t EncodeBytes(std::array<uint8_t, 8> bytes) {
    uint64_t raw = 0;
    for (int i = 0; i < 8; ++i)
        raw |= static_cast<uint64_t>(bytes[i]) << (8 * i);
    return static_cast<int64_t>(raw);
}

class StringKeyedOracle {
public:
    uint16_t Resolve(int64_t raw_symbol) {
        std::string symbol = Int64ToTicker(raw_symbol);
        auto it = symbols_to_ids_.find(symbol);
        if (it != symbols_to_ids_.end()) return it->second;
        if (ids_to_symbols_.size() >= std::numeric_limits<uint16_t>::max())
            throw std::runtime_error("symbol dictionary overflow");
        uint16_t id = static_cast<uint16_t>(ids_to_symbols_.size());
        ids_to_symbols_.push_back(symbol);
        symbols_to_ids_[symbol] = id;
        return id;
    }

    const std::vector<std::string>& Symbols() const { return ids_to_symbols_; }

private:
    std::unordered_map<std::string, uint16_t> symbols_to_ids_;
    std::vector<std::string> ids_to_symbols_;
};

}  // namespace

TEST(SymbolDictWorkerTest, TrailingVsEmbeddedAndLeadingSpacesAreDistinct) {
    const std::vector<std::pair<int64_t, std::string>> cases = {
        {EncodeTicker("        "), ""},         {EncodeTicker("A       "), "A"},
        {EncodeTicker(" A      "), " A"},       {EncodeTicker("  A     "), "  A"},
        {EncodeTicker("A B     "), "A B"},      {EncodeTicker("A  B    "), "A  B"},
        {EncodeTicker(" A  B   "), " A  B"},    {EncodeTicker("A     B "), "A     B"},
        {EncodeTicker("       A"), "       A"},
    };

    TestWorker worker;
    std::unordered_set<uint16_t> seen_ids;
    for (size_t i = 0; i < cases.size(); ++i) {
        const uint16_t id = worker.Resolve(cases[i].first);
        EXPECT_EQ(id, static_cast<uint16_t>(i));
        EXPECT_TRUE(seen_ids.insert(id).second);
        EXPECT_EQ(worker.Symbols()[id], cases[i].second);
    }

    // Re-resolving in reverse order returns the exact same IDs without adding entries.
    for (size_t i = cases.size(); i-- > 0;) {
        EXPECT_EQ(worker.Resolve(cases[i].first), static_cast<uint16_t>(i));
    }
    EXPECT_EQ(worker.Symbols().size(), cases.size());
}

TEST(SymbolDictWorkerTest, NulControlAndHighBitBytesPreserveInjectivity) {
    const std::vector<std::pair<int64_t, std::string>> cases = {
        {EncodeBytes({' ', ' ', ' ', ' ', ' ', ' ', ' ', ' '}), ""},
        {EncodeBytes({0x00, ' ', ' ', ' ', ' ', ' ', ' ', ' '}), std::string(1, '\0')},
        {EncodeBytes({0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}), std::string(8, '\0')},
        {EncodeBytes({'A', 'A', 'P', 'L', ' ', ' ', ' ', ' '}), "AAPL"},
        {EncodeBytes({'A', 'A', 'P', 'L', 0x00, ' ', ' ', ' '}), std::string("AAPL\0", 5)},
        {EncodeBytes({'A', 'A', 'P', 'L', 0x00, 0x00, 0x00, 0x00}), std::string("AAPL\0\0\0\0", 8)},
        {EncodeBytes({'A', 'A', 'P', 'L', ' ', ' ', ' ', 0x00}), std::string("AAPL   \0", 8)},
        {EncodeBytes({' ', ' ', ' ', ' ', ' ', ' ', ' ', 0x00}), std::string("       \0", 8)},
        {EncodeBytes({'A', '\t', ' ', ' ', ' ', ' ', ' ', ' '}), "A\t"},
        {EncodeBytes({'A', '\n', ' ', ' ', ' ', ' ', ' ', ' '}), "A\n"},
        {EncodeBytes({'A', '\r', ' ', ' ', ' ', ' ', ' ', ' '}), "A\r"},
        {EncodeBytes({0x01, 0x1F, 0x7F, ' ', ' ', ' ', ' ', ' '}), std::string("\x01\x1F\x7F", 3)},
        {EncodeBytes({0x01, ' ', ' ', ' ', ' ', ' ', ' ', 0x1F}), std::string("\x01      \x1F", 8)},
        {EncodeBytes({'A', ' ', ' ', ' ', ' ', ' ', ' ', 0x80}), std::string("A      \x80", 8)},
        {std::numeric_limits<int64_t>::min(), Int64ToTicker(std::numeric_limits<int64_t>::min())},
        {std::numeric_limits<int64_t>::max(), Int64ToTicker(std::numeric_limits<int64_t>::max())},
        {int64_t{-1}, std::string(8, '\xFF')},
    };

    TestWorker worker;
    std::unordered_set<std::string> seen_tickers;
    for (size_t i = 0; i < cases.size(); ++i) {
        const auto& [raw, expected] = cases[i];
        ASSERT_EQ(Int64ToTicker(raw), expected);
        ASSERT_TRUE(seen_tickers.insert(expected).second) << "Duplicate expected ticker at index " << i;
        EXPECT_EQ(worker.Resolve(raw), static_cast<uint16_t>(i));
    }
    EXPECT_EQ(worker.Symbols().size(), cases.size());

    for (size_t i = 0; i < cases.size(); ++i) {
        EXPECT_EQ(worker.Resolve(cases[i].first), static_cast<uint16_t>(i));
        EXPECT_EQ(worker.Symbols()[i], cases[i].second);
    }
}

TEST(SymbolDictWorkerTest, MatchesStringKeyedOracleAcrossMixedStream) {
    const std::vector<int64_t> unique_inputs = {
        EncodeTicker("AAPL    "),
        EncodeTicker("BRK.B   "),
        EncodeTicker("        "),
        EncodeTicker("  AB    "),
        EncodeTicker("A B     "),
        EncodeTicker("A  B    "),
        EncodeTicker("ABCDEFGH"),
        EncodeBytes({'A', 'A', 'P', 'L', 0x00, ' ', ' ', ' '}),
        EncodeBytes({'A', 'A', 'P', 'L', ' ', ' ', ' ', 0x00}),
        EncodeBytes({0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}),
        EncodeBytes({'\t', 'X', '\n', ' ', ' ', ' ', ' ', ' '}),
        EncodeBytes({0x7F, 0x80, 0xFF, ' ', ' ', ' ', ' ', ' '}),
        int64_t{-1},
        std::numeric_limits<int64_t>::min(),
        std::numeric_limits<int64_t>::max(),
    };

    TestWorker worker;
    StringKeyedOracle oracle;

    // Interleave first-seen insertions with repeated lookups in varied orders.
    for (int round = 0; round < 3; ++round) {
        for (size_t i = 0; i < unique_inputs.size(); ++i) {
            const int64_t raw = unique_inputs[(i * 7 + static_cast<size_t>(round) * 3) % unique_inputs.size()];
            EXPECT_EQ(worker.Resolve(raw), oracle.Resolve(raw));
        }
    }
    EXPECT_EQ(worker.Symbols(), oracle.Symbols());
}
