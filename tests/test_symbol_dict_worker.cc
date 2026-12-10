#include <gtest/gtest.h>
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
}
