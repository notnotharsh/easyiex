#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <boost/lockfree/spsc_queue.hpp>

template <typename WorkerT, typename MsgT>
class WorkerPool {
    static constexpr size_t kQueueCapacity = 1 << 16;
    static constexpr size_t kBatchSize = 512;

public:
    explicit WorkerPool(std::string base_path, int n_workers = std::max(1u, std::thread::hardware_concurrency())) {
        const size_t count = static_cast<size_t>(std::max(1, n_workers));
        shards_.reserve(count);
        shard_mask_ = (count & (count - 1)) == 0 ? (count - 1) : 0;
        for (size_t i = 0; i < count; ++i)
            shards_.push_back(std::make_unique<Shard>(static_cast<int>(i), base_path));
        for (auto& s : shards_)
            s->thread = std::thread([p = s.get()] {
                std::array<MsgT, kBatchSize> batch;
                while (!p->done.load(std::memory_order_acquire) || !p->queue.empty()) {
                    const size_t n = p->queue.pop(batch.data(), batch.size());
                    if (n > 0) {
                        for (size_t i = 0; i < n; ++i)
                            p->worker.Process(batch[i]);
                    } else {
                        std::this_thread::yield();
                    }
                }
                p->worker.Close();
            });
    }

    ~WorkerPool() { Close(); }

    void Dispatch(int64_t symbol_key, const MsgT& msg) {
        const size_t h = std::hash<int64_t>{}(symbol_key);
        const size_t idx = shard_mask_ ? (h & shard_mask_) : (h % shards_.size());
        Shard& s = *shards_[idx];
        s.prod_buf[s.prod_count++] = msg;
        if (s.prod_count == kBatchSize) FlushBatch(s);
    }

    void Close() {
        if (closed_) return;
        closed_ = true;
        for (auto& s : shards_) {
            FlushBatch(*s);
            s->done.store(true, std::memory_order_release);
        }
        for (auto& s : shards_) {
            if (s->thread.joinable()) s->thread.join();
        }
    }

    template <typename Fn>
    void ForEachWorker(Fn&& fn) const {
        for (size_t i = 0; i < shards_.size(); ++i)
            fn(static_cast<int>(i), shards_[i]->worker);
    }

private:
    struct Shard {
        WorkerT worker;
        boost::lockfree::spsc_queue<MsgT, boost::lockfree::capacity<kQueueCapacity>> queue;
        std::thread thread;
        std::atomic<bool> done{false};
        alignas(64) std::array<MsgT, kBatchSize> prod_buf{};
        size_t prod_count = 0;
        Shard(int idx, const std::string& base_path) : worker(idx, base_path) {}
    };

    static void FlushBatch(Shard& s) {
        size_t pushed = 0;
        while (pushed < s.prod_count) {
            const size_t n = s.queue.push(s.prod_buf.data() + pushed, s.prod_count - pushed);
            if (n > 0) {
                pushed += n;
            } else {
                std::this_thread::yield();
            }
        }
        s.prod_count = 0;
    }

    std::vector<std::unique_ptr<Shard>> shards_;
    size_t shard_mask_ = 0;
    bool closed_ = false;
};
