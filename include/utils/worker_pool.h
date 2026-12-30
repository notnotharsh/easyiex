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
    static constexpr uint32_t kSleepingBit = 1u;
    static constexpr uint32_t kSeqStep = 2u;

public:
    static int DefaultWorkerCount() noexcept {
        return static_cast<int>(std::max(1u, std::thread::hardware_concurrency()));
    }

    template <typename... WorkerArgs>
    explicit WorkerPool(std::string base_path, int n_workers = DefaultWorkerCount(), const WorkerArgs&... worker_args) {
        const size_t count = static_cast<size_t>(std::max(1, n_workers));
        shards_.reserve(count);
        shard_mask_ = (count & (count - 1)) == 0 ? (count - 1) : 0;
        for (size_t i = 0; i < count; ++i)
            shards_.push_back(std::make_unique<Shard>(static_cast<int>(i), base_path, worker_args...));
    }

    ~WorkerPool() { Close(); }

    void Dispatch(int64_t symbol_key, const MsgT& msg) {
        const size_t h = std::hash<int64_t>{}(symbol_key);
        const size_t idx = shard_mask_ ? (h & shard_mask_) : (h % shards_.size());
        Shard& s = *shards_[idx];
        s.prod_buf[s.prod_count++] = msg;
        if (s.prod_count == kBatchSize) {
            if (!s.started) {
                s.queue = std::make_unique<Queue>();
                FlushBatch(s);
                StartShard(s);
            } else {
                FlushBatch(s);
            }
        }
    }

    void Close() {
        if (closed_) return;
        closed_ = true;
        for (auto& s : shards_) {
            if (!s->started) continue;
            FlushBatch(*s);
            s->done.store(true, std::memory_order_release);
            Notify(*s);
        }
        for (auto& s : shards_) {
            if (s->started) continue;
            for (size_t i = 0; i < s->prod_count; ++i)
                s->worker.Process(s->prod_buf[i]);
            s->prod_count = 0;
            s->worker.Close();
        }
        for (auto& s : shards_) {
            if (s->thread.joinable()) s->thread.join();
            s->queue.reset();
        }
    }

    template <typename Fn>
    void ForEachWorker(Fn&& fn) const {
        for (size_t i = 0; i < shards_.size(); ++i)
            fn(static_cast<int>(i), shards_[i]->worker);
    }

private:
    using Queue = boost::lockfree::spsc_queue<MsgT, boost::lockfree::capacity<kQueueCapacity>>;

    struct Shard {
        WorkerT worker;
        std::unique_ptr<Queue> queue;
        std::thread thread;
        alignas(64) std::atomic<bool> done{false};
        alignas(64) std::atomic<uint32_t> wake_state{0};
        alignas(64) std::array<MsgT, kBatchSize> prod_buf{};
        size_t prod_count = 0;
        bool started = false;
        template <typename... WorkerArgs>
        Shard(int idx, const std::string& base_path, const WorkerArgs&... worker_args)
            : worker(idx, base_path, worker_args...) {}
    };

    static void StartShard(Shard& s) {
        s.started = true;
        s.thread = std::thread([p = &s] {
            std::array<MsgT, kBatchSize> batch;
            for (;;) {
                const size_t n = p->queue->pop(batch.data(), batch.size());
                if (n > 0) {
                    for (size_t i = 0; i < n; ++i)
                        p->worker.Process(batch[i]);
                    continue;
                }
                if (p->done.load(std::memory_order_acquire)) {
                    if (p->queue->empty()) break;
                    continue;
                }
                const uint32_t seq = p->wake_state.fetch_or(kSleepingBit, std::memory_order_acq_rel) | kSleepingBit;
                if (p->queue->empty() && !p->done.load(std::memory_order_acquire)) {
                    p->wake_state.wait(seq, std::memory_order_acquire);
                }
                p->wake_state.fetch_and(~kSleepingBit, std::memory_order_relaxed);
            }
            p->worker.Close();
        });
    }

    static void Notify(Shard& s) {
        const uint32_t prev = s.wake_state.fetch_add(kSeqStep, std::memory_order_acq_rel);
        if (prev & kSleepingBit) {
            s.wake_state.notify_one();
        }
    }

    static void FlushBatch(Shard& s) {
        if (s.prod_count == 0) return;
        size_t pushed = 0;
        while (pushed < s.prod_count) {
            const size_t n = s.queue->push(s.prod_buf.data() + pushed, s.prod_count - pushed);
            if (n > 0) {
                pushed += n;
                Notify(s);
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
