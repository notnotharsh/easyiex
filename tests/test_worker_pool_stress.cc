#include <arrow/api.h>
#include <arrow/io/api.h>
#include <gtest/gtest.h>
#include <parquet/arrow/reader.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "processors/tops_workers/quote_update_worker.h"
#include "processors/tops_workers/trade_report_worker.h"
#include "utils/worker_pool.h"

namespace {

constexpr size_t kQueueCapacity = 1u << 16;
constexpr size_t kBatchSize = 512;
using SeqMap = std::unordered_map<int64_t, uint64_t>;
using CountMap = std::unordered_map<std::string, int64_t>;

struct SeqMsg {
    int64_t symbol_key;
    uint64_t seq;
};

int64_t EncodeSymbol(std::string_view ticker) {
    uint64_t raw = 0;
    for (size_t i = 0; i < 8; ++i)
        raw |= static_cast<uint64_t>(i < ticker.size() ? static_cast<uint8_t>(ticker[i]) : uint8_t{' '}) << (8 * i);
    return static_cast<int64_t>(raw);
}

struct RecordingWorker {
    inline static std::atomic<size_t> g_processed{0}, g_closes{0}, g_order_errors{0};
    int shard_idx;
    std::string base_path;
    size_t processed = 0, order_errors = 0, close_calls = 0;
    SeqMap next_seq;

    RecordingWorker(int idx, const std::string& path) : shard_idx(idx), base_path(path) {}

    void Process(const SeqMsg& msg) {
        uint64_t& expected = next_seq[msg.symbol_key];
        if (msg.seq != expected) ++order_errors;
        expected = msg.seq + 1;
        ++processed;
    }

    void Close() {
        ++close_calls;
        g_processed.fetch_add(processed, std::memory_order_relaxed);
        g_order_errors.fetch_add(order_errors, std::memory_order_relaxed);
        g_closes.fetch_add(1, std::memory_order_relaxed);
    }
};

struct ThrottledWorker : RecordingWorker {
    inline static std::array<std::atomic<size_t>, 2> g_produced{};
    inline static std::array<std::atomic<bool>, 2> g_hit_gate{};
    using RecordingWorker::RecordingWorker;

    void Process(const SeqMsg& msg) {
        if (processed == 0 && shard_idx >= 0 && shard_idx < 2) {
            auto& prod = g_produced[shard_idx];
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
            while (prod.load(std::memory_order_acquire) < kQueueCapacity && std::chrono::steady_clock::now() < deadline)
                std::this_thread::yield();
            g_hit_gate[shard_idx].store(prod.load(std::memory_order_acquire) >= kQueueCapacity,
                                        std::memory_order_release);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        } else if ((processed & 0x3FFF) == 0)
            std::this_thread::yield();
        RecordingWorker::Process(msg);
    }
};

std::vector<int64_t> KeysForShards(int n_workers) {
    std::vector<int64_t> keys(static_cast<size_t>(n_workers), -1);
    int found = 0;
    for (int64_t k = 1; found < n_workers; ++k) {
        const size_t s = std::hash<int64_t>{}(k) % static_cast<size_t>(n_workers);
        if (keys[s] == -1) {
            keys[s] = k;
            ++found;
        }
    }
    return keys;
}

template <typename WorkerT>
void VerifyMockPool(const WorkerPool<WorkerT, SeqMsg>& pool, int n_workers, const std::string& expected_base,
                    const SeqMap& sent_seq, size_t expected_total) {
    int visited = 0;
    size_t total_processed = 0;
    std::unordered_set<int64_t> owned_keys;
    pool.ForEachWorker([&](int idx, const WorkerT& w) {
        EXPECT_EQ(idx, visited++);
        EXPECT_EQ(w.shard_idx, idx);
        EXPECT_EQ(w.base_path, expected_base);
        EXPECT_EQ(w.order_errors, 0u);
        EXPECT_EQ(w.close_calls, 1u);
        total_processed += w.processed;
        for (const auto& [key, count] : w.next_seq) {
            EXPECT_EQ(static_cast<size_t>(idx), std::hash<int64_t>{}(key) % static_cast<size_t>(n_workers));
            EXPECT_EQ(count, sent_seq.at(key));
            EXPECT_TRUE(owned_keys.insert(key).second);
        }
    });
    EXPECT_EQ(visited, n_workers);
    EXPECT_EQ(total_processed, expected_total);
    EXPECT_EQ(owned_keys.size(), sent_seq.size());
}

void AssertParquetDir(const std::filesystem::path& dir, int64_t expected_total, const CountMap& expected_counts) {
    int64_t total_rows = 0, order_errors = 0, cross_shard_dups = 0;
    CountMap rows_per_symbol;
    std::unordered_set<std::string> seen_global;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        if (entry.path().extension() != ".parquet") continue;
        auto infile = arrow::io::ReadableFile::Open(entry.path().string()).ValueOrDie();
        auto reader = parquet::arrow::OpenFile(infile, arrow::default_memory_pool()).ValueOrDie();
        std::shared_ptr<arrow::Table> table;
        PARQUET_THROW_NOT_OK(reader->ReadTable(&table));
        auto combined = table->CombineChunks().ValueOrDie();
        const auto& ts_arr = static_cast<const arrow::UInt64Array&>(*combined->GetColumnByName("timestamp")->chunk(0));
        const auto sym_arr = combined->GetColumnByName("symbol")->chunk(0);
        const auto* dict_arr = sym_arr->type_id() == arrow::Type::DICTIONARY
                                   ? static_cast<const arrow::DictionaryArray*>(sym_arr.get())
                                   : nullptr;
        const auto* str_arr =
            static_cast<const arrow::StringArray*>(dict_arr ? dict_arr->dictionary().get() : sym_arr.get());

        std::unordered_map<std::string, uint64_t> last_ts;
        for (int64_t r = 0; r < combined->num_rows(); ++r) {
            const std::string sym = str_arr->GetString(dict_arr ? dict_arr->GetValueIndex(r) : r);
            if (auto [it, ins] = last_ts.emplace(sym, ts_arr.Value(r)); !ins) {
                if (ts_arr.Value(r) <= it->second) ++order_errors;
                it->second = ts_arr.Value(r);
            }
            ++rows_per_symbol[sym];
            ++total_rows;
        }
        for (const auto& [sym, _] : last_ts)
            if (!seen_global.insert(sym).second) ++cross_shard_dups;
    }
    EXPECT_EQ(total_rows, expected_total);
    EXPECT_EQ(order_errors, 0);
    EXPECT_EQ(cross_shard_dups, 0);
    EXPECT_EQ(rows_per_symbol, expected_counts);
}

}  // namespace

TEST(WorkerPoolUnit, DeterministicRoutingAndForEachWorker) {
    for (int n_workers : {1, 4}) {
        const std::string base = "unit_base_" + std::to_string(n_workers);
        WorkerPool<RecordingWorker, SeqMsg> pool(base, n_workers);
        SeqMap sent_seq;
        for (size_t seq = 0; seq < 20; ++seq)
            for (size_t sym = 0; sym < 32; ++sym) {
                int64_t key = 1000 + static_cast<int64_t>(sym) * 17;
                pool.Dispatch(key, SeqMsg{key, sent_seq[key]++});
            }
        pool.Close();
        VerifyMockPool(pool, n_workers, base, sent_seq, 32 * 20);
    }
}

TEST(WorkerPoolUnit, EmptyPoolShutdownAndIdempotentDoubleClose) {
    const size_t closes_before = RecordingWorker::g_closes.load();
    {
        WorkerPool<RecordingWorker, SeqMsg> pool("empty_", 4);
        pool.Close();
        pool.Close();
        VerifyMockPool(pool, 4, "empty_", {}, 0);
    }
    EXPECT_EQ(RecordingWorker::g_closes.load() - closes_before, 4u);
}

TEST(WorkerPoolStress, BackpressureExceedingQueueCapacityPreservesFifo) {
    constexpr int kWorkers = 2;
    constexpr size_t kMsgsPerShard = kQueueCapacity + 6000;
    std::array<std::vector<int64_t>, kWorkers> shard_keys;
    for (int64_t k = 1; shard_keys[0].size() < 4 || shard_keys[1].size() < 4; ++k) {
        size_t s = std::hash<int64_t>{}(k) % kWorkers;
        if (shard_keys[s].size() < 4) shard_keys[s].push_back(k);
    }
    for (int s = 0; s < kWorkers; ++s) {
        ThrottledWorker::g_produced[s].store(0, std::memory_order_relaxed);
        ThrottledWorker::g_hit_gate[s].store(false, std::memory_order_relaxed);
    }

    WorkerPool<ThrottledWorker, SeqMsg> pool("bp_", kWorkers);
    SeqMap sent_seq;
    for (size_t i = 0; i < kMsgsPerShard; ++i)
        for (int s = 0; s < kWorkers; ++s) {
            int64_t key = shard_keys[s][i % shard_keys[s].size()];
            ThrottledWorker::g_produced[s].fetch_add(1, std::memory_order_release);
            pool.Dispatch(key, SeqMsg{key, sent_seq[key]++});
        }
    pool.Close();

    VerifyMockPool(pool, kWorkers, "bp_", sent_seq, kMsgsPerShard * kWorkers);
    pool.ForEachWorker([&](int idx, const ThrottledWorker& w) {
        EXPECT_TRUE(ThrottledWorker::g_hit_gate[idx].load(std::memory_order_acquire));
        EXPECT_EQ(w.processed, kMsgsPerShard);
    });
}

TEST(WorkerPoolStress, MultiSymbolBurstAndHotKeySkewMockWorkers) {
    constexpr int kWorkers = 6;
    constexpr size_t kSymbols = 128, kTotalMsgs = 50000;
    WorkerPool<RecordingWorker, SeqMsg> pool("skew_", kWorkers);
    SeqMap sent_seq;
    for (size_t i = 0; i < kTotalMsgs; ++i) {
        int64_t key = (i % 5 != 0) ? static_cast<int64_t>(i % 2) : static_cast<int64_t>(2 + (i % (kSymbols - 2)));
        pool.Dispatch(key, SeqMsg{key, sent_seq[key]++});
    }
    pool.Close();
    VerifyMockPool(pool, kWorkers, "skew_", sent_seq, kTotalMsgs);
}

TEST(WorkerPoolStress, RealParquetWorkersBurstAndHotKeySkew) {
    namespace fs = std::filesystem;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path tmp = fs::temp_directory_path() / ("easyiex_wp_stress_" + std::to_string(stamp));
    const fs::path quotes_dir = tmp / "quotes", trades_dir = tmp / "trades";
    for (const auto& d : {quotes_dir, trades_dir})
        fs::create_directories(d);
    const std::shared_ptr<void> cleanup(nullptr, [&](void*) {
        std::error_code ec;
        fs::remove_all(tmp, ec);
    });
    std::vector<std::pair<std::string, int64_t>> symbols;
    for (const auto& t : {"AAPL", "SPY", "TSLA", "MSFT"})
        symbols.emplace_back(t, EncodeSymbol(t));
    for (int i = 0; i < 60; ++i)
        symbols.emplace_back("SYM" + std::to_string(100 + i), EncodeSymbol("SYM" + std::to_string(100 + i)));
    // Pre-initialize uninstrumented libarrow/libparquet singletons on the main thread for TSan.
    {
        QuoteUpdateWorker w(0, (tmp / "warmup_").string());
        w.Process(QuoteUpdateMsg{1, symbols[0].second, 1, 1, 2, 1, 0, 1});
        w.Close();
    }
    constexpr int kWorkers = 4;
    constexpr size_t kTotalMsgs = 12000;
    CountMap expected_counts;
    {
        WorkerPool<QuoteUpdateWorker, QuoteUpdateMsg> quote_pool((quotes_dir / "shard_").string(), kWorkers);
        WorkerPool<TradeReportWorker, TradeReportMsg> trade_pool((trades_dir / "shard_").string(), kWorkers);
        for (size_t i = 0; i < kTotalMsgs; ++i) {
            const auto& [ticker, key] = symbols[(i % 5 < 3) ? 0 : (i % symbols.size())];
            ++expected_counts[ticker];
            quote_pool.Dispatch(key, QuoteUpdateMsg{1'000'000ULL + i, key, 100, 1500000, 1500100, 200, 0x00, 1});
            trade_pool.Dispatch(key,
                                TradeReportMsg{1'000'000ULL + i, key, 50, 1500050, static_cast<int64_t>(i + 1), 0, 1});
        }
        quote_pool.Close();
        trade_pool.Close();
        auto check_disjoint = [&](const auto& pool) {
            std::unordered_set<std::string> syms;
            pool.ForEachWorker([&](int, const auto& w) {
                for (const auto& s : w.Symbols())
                    EXPECT_TRUE(syms.insert(s).second);
            });
            EXPECT_EQ(syms.size(), symbols.size());
        };
        check_disjoint(quote_pool);
        check_disjoint(trade_pool);
    }
    AssertParquetDir(quotes_dir, static_cast<int64_t>(kTotalMsgs), expected_counts);
    AssertParquetDir(trades_dir, static_cast<int64_t>(kTotalMsgs), expected_counts);
}

TEST(WorkerPoolStress, RepeatedStartDispatchCloseLifecycle) {
    using W = RecordingWorker;
    for (int iter = 0; iter < 25; ++iter) {
        const size_t proc0 = W::g_processed.load(), close0 = W::g_closes.load(), err0 = W::g_order_errors.load();
        {
            WorkerPool<W, SeqMsg> pool("life_" + std::to_string(iter), 4);
            SeqMap sent_seq;
            for (size_t i = 0; i < 2000; ++i) {
                int64_t key = static_cast<int64_t>((iter * 31 + i) % 32);
                pool.Dispatch(key, SeqMsg{key, sent_seq[key]++});
            }
            if (iter % 2 == 0) {
                pool.Close();
                pool.Close();
            }
        }
        EXPECT_EQ(W::g_processed.load() - proc0, 2000u);
        EXPECT_EQ(W::g_closes.load() - close0, 4u);
        EXPECT_EQ(W::g_order_errors.load(), err0);
    }
}

TEST(WorkerPoolUnit, BatchBoundariesAndShardRouting) {
    for (const std::vector<size_t>& counts :
         {std::vector<size_t>{2 * kBatchSize + 73, kBatchSize, kBatchSize - 1, 0},
          std::vector<size_t>{2 * kBatchSize + 73, kBatchSize + 1, kBatchSize, kBatchSize - 1, 1}}) {
        const int n_workers = static_cast<int>(counts.size());
        const auto keys = KeysForShards(n_workers);
        const std::string base = "batch_" + std::to_string(n_workers);
        WorkerPool<RecordingWorker, SeqMsg> pool(base, n_workers);
        SeqMap sent_seq;
        size_t expected_total = 0;
        for (int s = 0; s < n_workers; ++s) {
            const int64_t key = keys[s];
            for (size_t i = 0; i < counts[s]; ++i)
                pool.Dispatch(key, SeqMsg{key, sent_seq[key]++});
            expected_total += counts[s];
        }
        pool.Close();

        VerifyMockPool(pool, n_workers, base, sent_seq, expected_total);
        pool.ForEachWorker([&](int idx, const RecordingWorker& w) { EXPECT_EQ(w.processed, counts[idx]); });
    }

    WorkerPool<RecordingWorker, SeqMsg> clamped("clamped_", 0);
    SeqMap sent_seq;
    for (size_t i = 0; i < kBatchSize + 5; ++i)
        clamped.Dispatch(42, SeqMsg{42, sent_seq[42]++});
    clamped.Close();
    VerifyMockPool(clamped, 1, "clamped_", sent_seq, kBatchSize + 5);
}

TEST(WorkerPoolStress, IntermittentBurstsWakeSleepingWorkersWithoutLostWakeups) {
    constexpr int kWorkers = 4;
    const auto keys = KeysForShards(kWorkers);
    WorkerPool<RecordingWorker, SeqMsg> pool("wake_", kWorkers);
    SeqMap sent_seq;
    size_t expected_total = 0;

    // Shards 0 and 1 receive multiple spaced-out full batches (exercising sleep/wake cycles);
    // shard 2 receives a sub-batch tail only; shard 3 remains completely idle.
    for (int burst = 0; burst < 6; ++burst) {
        for (int s : {0, 1}) {
            for (size_t i = 0; i < kBatchSize; ++i) {
                const int64_t key = keys[static_cast<size_t>(s)];
                pool.Dispatch(key, SeqMsg{key, sent_seq[key]++});
                ++expected_total;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    for (size_t i = 0; i < 17; ++i) {
        pool.Dispatch(keys[0], SeqMsg{keys[0], sent_seq[keys[0]]++});
        pool.Dispatch(keys[2], SeqMsg{keys[2], sent_seq[keys[2]]++});
        expected_total += 2;
    }
    // Pause before Close() so started workers go back to sleep before shutdown wakeup.
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    pool.Close();

    const std::array<size_t, kWorkers> expected_counts = {6 * kBatchSize + 17, 6 * kBatchSize, 17u, 0u};
    VerifyMockPool(pool, kWorkers, "wake_", sent_seq, expected_total);
    pool.ForEachWorker(
        [&](int idx, const RecordingWorker& w) { EXPECT_EQ(w.processed, expected_counts[static_cast<size_t>(idx)]); });
}
