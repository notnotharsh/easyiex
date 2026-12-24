#pragma once
#include <cstdint>

struct QuoteUpdate {
    uint64_t timestamp;
    uint16_t symbol_id;
    uint32_t bid_size;
    int64_t bid_price;
    int64_t ask_price;
    uint32_t ask_size;
    uint8_t flags;
    uint8_t session;
};

struct QuoteUpdateMsg {
    uint64_t timestamp;
    int64_t raw_symbol;
    uint32_t bid_size;
    int64_t bid_price;
    int64_t ask_price;
    uint32_t ask_size;
    uint8_t flags;
    uint8_t session;
};

struct TradeReport {
    uint64_t timestamp;
    uint16_t symbol_id;
    uint32_t size;
    int64_t price;
    int64_t trade_id;
    uint8_t sale_condition_flags;
    uint8_t session;
    uint64_t seq_num = 0;
};

struct TradeReportMsg {
    uint64_t timestamp;
    int64_t raw_symbol;
    uint32_t size;
    int64_t price;
    int64_t trade_id;
    uint8_t sale_condition_flags;
    uint8_t session;
    uint64_t seq_num = 0;
};

struct TradeBreak {
    uint64_t timestamp;
    uint16_t symbol_id;
    uint32_t size;
    int64_t price;
    int64_t trade_id;
    uint8_t sale_condition_flags;
    uint8_t session;
    uint64_t seq_num = 0;
};

struct TradeBreakMsg {
    uint64_t timestamp;
    int64_t raw_symbol;
    uint32_t size;
    int64_t price;
    int64_t trade_id;
    uint8_t sale_condition_flags;
    uint8_t session;
    uint64_t seq_num = 0;
};

struct OfficialPrice {
    uint64_t timestamp;
    uint16_t symbol_id;
    uint8_t price_type;
    int64_t price;
    uint8_t session;
    uint64_t seq_num = 0;
};

struct OfficialPriceMsg {
    uint64_t timestamp;
    int64_t raw_symbol;
    uint8_t price_type;
    int64_t price;
    uint8_t session;
    uint64_t seq_num = 0;
};

enum class BookSide : uint8_t { Buy = 0, Sell = 1 };

struct PriceLevelUpdate {
    uint64_t seq_num;
    uint64_t timestamp;
    uint16_t symbol_id;
    BookSide side;
    int64_t price;
    uint32_t size;
    uint8_t event_flags;
    uint8_t session;
};

struct PriceLevelUpdateMsg {
    uint64_t seq_num;
    uint64_t timestamp;
    int64_t raw_symbol;
    int64_t price;
    uint32_t size;
    BookSide side;
    uint8_t event_flags;
    uint8_t session;

    bool operator==(const PriceLevelUpdateMsg&) const = default;
};