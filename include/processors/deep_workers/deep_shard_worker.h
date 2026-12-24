#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

#include "book/order_book.h"
#include "persistence/book_l2_table_builder.h"
#include "persistence/official_price_table_builder.h"
#include "persistence/price_level_update_table_builder.h"
#include "persistence/trade_break_table_builder.h"
#include "persistence/trade_report_table_builder.h"
#include "utils/endian_utils.h"
#include "utils/structures.h"

struct DeepShardOptions {
    bool write_deltas = true;
    size_t book_depth = 10;
};

using DeepMsg = std::variant<PriceLevelUpdateMsg, TradeReportMsg, TradeBreakMsg, OfficialPriceMsg>;

enum class DeepTable : uint8_t {
    Trades = 1 << 0,
    Breaks = 1 << 1,
    OfficialPrices = 1 << 2,
    PriceLevelUpdates = 1 << 3,
    BookL2 = 1 << 4,
};

class DeepShardWorker {
public:
    DeepShardWorker(int shard_idx, const std::string& output_dir, DeepShardOptions options = {})
        : book_depth_(options.book_depth),
          trades_(ids_to_symbols_, ShardPath(output_dir, "trades", shard_idx), 1'000'000, /*include_seq_num=*/true),
          breaks_(ids_to_symbols_, ShardPath(output_dir, "breaks", shard_idx), 1'000'000, /*include_seq_num=*/true),
          official_(ids_to_symbols_, ShardPath(output_dir, "official_prices", shard_idx), 1'000'000,
                    /*include_seq_num=*/true) {
        if (options.write_deltas) {
            deltas_.emplace(ids_to_symbols_, ShardPath(output_dir, "price_level_updates", shard_idx));
        }
        if (book_depth_ > 0) {
            book_l2_.emplace(ids_to_symbols_, ShardPath(output_dir, "book_l2", shard_idx), book_depth_);
        }
    }

    void Process(const DeepMsg& msg) {
        std::visit([this](const auto& m) { Handle(m); }, msg);
    }

    void Close() {
        trades_.Close();
        breaks_.Close();
        official_.Close();
        if (deltas_) deltas_->Close();
        if (book_l2_) book_l2_->Close();
    }

    std::vector<std::string> Symbols(DeepTable table) const {
        std::vector<std::string> out;
        const uint8_t bit = static_cast<uint8_t>(table);
        for (size_t i = 0; i < ids_to_symbols_.size(); ++i) {
            if (table_mask_[i] & bit) out.push_back(ids_to_symbols_[i]);
        }
        return out;
    }

private:
    static constexpr uint8_t kEventProcessingComplete = 0x01;

    struct BookState {
        OrderBook book;
        BookSnapshot last_emitted;
    };

    static std::string ShardPath(const std::string& output_dir, const char* table, int shard_idx) {
        return output_dir + "/" + table + "/" + table + "_" + std::to_string(shard_idx) + ".parquet";
    }

    uint16_t ResolveSymbol(int64_t raw_symbol) {
        const auto it = symbols_to_ids_.find(raw_symbol);
        if (it != symbols_to_ids_.end()) return it->second;
        if (ids_to_symbols_.size() >= std::numeric_limits<uint16_t>::max()) {
            throw std::runtime_error("symbol dictionary overflow");
        }
        const uint16_t id = static_cast<uint16_t>(ids_to_symbols_.size());
        ids_to_symbols_.push_back(Int64ToTicker(raw_symbol));
        table_mask_.push_back(0);
        if (book_l2_) books_.emplace_back();
        symbols_to_ids_.emplace(raw_symbol, id);
        return id;
    }

    void MarkSeen(uint16_t sym_id, DeepTable table) noexcept { table_mask_[sym_id] |= static_cast<uint8_t>(table); }

    void Handle(const PriceLevelUpdateMsg& msg) {
        if (!deltas_ && !book_l2_) return;
        const uint16_t sym_id = ResolveSymbol(msg.raw_symbol);
        if (deltas_) {
            deltas_->AddRow(
                {msg.seq_num, msg.timestamp, sym_id, msg.side, msg.price, msg.size, msg.event_flags, msg.session});
            MarkSeen(sym_id, DeepTable::PriceLevelUpdates);
        }
        if (!book_l2_) return;

        auto& state = books_[sym_id];
        state.book.Apply(msg);
        if (msg.event_flags != kEventProcessingComplete) return;

        const auto top_bids = state.book.TopBids(book_depth_);
        const auto top_asks = state.book.TopAsks(book_depth_);
        if (std::ranges::equal(top_bids, state.last_emitted.bids) &&
            std::ranges::equal(top_asks, state.last_emitted.asks)) {
            return;
        }
        book_l2_->AddRow({msg.seq_num, msg.timestamp, sym_id, top_bids, top_asks, msg.session});
        MarkSeen(sym_id, DeepTable::BookL2);
        state.last_emitted.bids.assign(top_bids.begin(), top_bids.end());
        state.last_emitted.asks.assign(top_asks.begin(), top_asks.end());
    }

    void Handle(const TradeReportMsg& msg) {
        const uint16_t sym_id = ResolveSymbol(msg.raw_symbol);
        trades_.AddRow({msg.timestamp, sym_id, msg.size, msg.price, msg.trade_id, msg.sale_condition_flags, msg.session,
                        msg.seq_num});
        MarkSeen(sym_id, DeepTable::Trades);
    }

    void Handle(const TradeBreakMsg& msg) {
        const uint16_t sym_id = ResolveSymbol(msg.raw_symbol);
        breaks_.AddRow({msg.timestamp, sym_id, msg.size, msg.price, msg.trade_id, msg.sale_condition_flags, msg.session,
                        msg.seq_num});
        MarkSeen(sym_id, DeepTable::Breaks);
    }

    void Handle(const OfficialPriceMsg& msg) {
        const uint16_t sym_id = ResolveSymbol(msg.raw_symbol);
        official_.AddRow({msg.timestamp, sym_id, msg.price_type, msg.price, msg.session, msg.seq_num});
        MarkSeen(sym_id, DeepTable::OfficialPrices);
    }

    size_t book_depth_;
    std::unordered_map<int64_t, uint16_t> symbols_to_ids_;
    std::vector<std::string> ids_to_symbols_;
    std::vector<uint8_t> table_mask_;
    std::vector<BookState> books_;
    TradeReportTableBuilder trades_;
    TradeBreakTableBuilder breaks_;
    OfficialPriceTableBuilder official_;
    std::optional<PriceLevelUpdateTableBuilder> deltas_;
    std::optional<BookL2TableBuilder> book_l2_;
};
