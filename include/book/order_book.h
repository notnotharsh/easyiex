#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "utils/structures.h"

struct PriceLevel {
    int64_t price = 0;
    uint32_t size = 0;

    bool operator==(const PriceLevel&) const = default;
};

struct BookSnapshot {
    std::vector<PriceLevel> bids;
    std::vector<PriceLevel> asks;

    bool operator==(const BookSnapshot&) const = default;
};

class OrderBook {
public:
    void Upsert(BookSide side, int64_t price, uint32_t size) {
        if (size == 0) {
            Delete(side, price);
            return;
        }
        auto& levels = SideLevels(side);
        const auto it = FindLevel(levels, side, price);
        if (it != levels.end() && it->price == price) {
            it->size = size;
        } else {
            levels.insert(it, PriceLevel{price, size});
        }
    }

    bool Delete(BookSide side, int64_t price) {
        auto& levels = SideLevels(side);
        const auto it = FindLevel(levels, side, price);
        if (it == levels.end() || it->price != price) return false;
        levels.erase(it);
        return true;
    }

    void Apply(BookSide side, int64_t price, uint32_t size) { Upsert(side, price, size); }
    void Apply(const PriceLevelUpdateMsg& msg) { Upsert(msg.side, msg.price, msg.size); }

    void Snapshot(size_t depth, BookSnapshot& out) const {
        const auto bids = TopBids(depth);
        const auto asks = TopAsks(depth);
        out.bids.assign(bids.begin(), bids.end());
        out.asks.assign(asks.begin(), asks.end());
    }

    BookSnapshot Snapshot(size_t depth) const {
        BookSnapshot snap;
        Snapshot(depth, snap);
        return snap;
    }

    std::span<const PriceLevel> Bids() const noexcept { return bids_; }
    std::span<const PriceLevel> Asks() const noexcept { return asks_; }

    std::span<const PriceLevel> TopBids(size_t depth) const noexcept {
        return std::span<const PriceLevel>{bids_}.first(std::min(depth, bids_.size()));
    }

    std::span<const PriceLevel> TopAsks(size_t depth) const noexcept {
        return std::span<const PriceLevel>{asks_}.first(std::min(depth, asks_.size()));
    }

    std::optional<PriceLevel> BestBid() const noexcept {
        return bids_.empty() ? std::nullopt : std::optional{bids_.front()};
    }

    std::optional<PriceLevel> BestAsk() const noexcept {
        return asks_.empty() ? std::nullopt : std::optional{asks_.front()};
    }

    bool Empty() const noexcept { return bids_.empty() && asks_.empty(); }

    void Clear() noexcept {
        bids_.clear();
        asks_.clear();
    }

private:
    static std::vector<PriceLevel>::iterator FindLevel(std::vector<PriceLevel>& levels, BookSide side,
                                                       int64_t price) noexcept {
        if (side == BookSide::Buy) {
            return std::lower_bound(levels.begin(), levels.end(), price,
                                    [](const PriceLevel& lvl, int64_t p) { return lvl.price > p; });
        }
        return std::lower_bound(levels.begin(), levels.end(), price,
                                [](const PriceLevel& lvl, int64_t p) { return lvl.price < p; });
    }

    std::vector<PriceLevel>& SideLevels(BookSide side) noexcept { return side == BookSide::Buy ? bids_ : asks_; }

    std::vector<PriceLevel> bids_;
    std::vector<PriceLevel> asks_;
};
