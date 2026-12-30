#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <utility>

#include "processors/deep_workers/deep_shard_worker.h"
#include "processors/iex_tp_processor.h"
#include "utils/worker_pool.h"

using DeepOptions = DeepShardOptions;

class DeepProcessor : public IexTpProcessor<DeepProcessor> {
public:
    static constexpr size_t kMinPriceLevelUpdateLength = 32;
    using PriceLevelHandler = std::function<void(const PriceLevelUpdateMsg&)>;

    explicit DeepProcessor(std::string pcap_name, std::string output_root = "output", DeepOptions options = {});
    void WriteToParquet();

    static std::optional<PriceLevelUpdateMsg> DecodePriceLevelUpdate(std::span<const std::byte> packet,
                                                                     uint64_t seq_num, uint8_t session) noexcept;

    void SetPriceLevelHandler(PriceLevelHandler handler) { price_level_handler_ = std::move(handler); }
    uint64_t PriceLevelUpdateCount() const noexcept { return price_level_update_count_; }

private:
    friend class IexTpProcessor<DeepProcessor>;

    enum class DeepMessageType : uint8_t {
        SecurityDirectoryMessage = 0x44,
        TradingStatusMessage = 0x48,
        RetailLiquidityIndicatorMessage = 0x49,
        OperationalHaltStatusMessage = 0x4f,
        ShortSalePriceTestStatusMessage = 0x50,
        SecurityEventMessage = 0x45,
        PriceLevelUpdateBuyMessage = 0x38,
        PriceLevelUpdateSellMessage = 0x35,
        TradeReportMessage = 0x54,
        OfficialPriceMessage = 0x58,
        TradeBreakMessage = 0x42,
        AuctionInformationMessage = 0x41
    };

    DeepOptions options_;
    std::string output_dir_;
    WorkerPool<DeepShardWorker, DeepMsg> shard_pool_;
    PriceLevelHandler price_level_handler_;
    uint64_t price_level_update_count_ = 0;

    static std::string SetupDeepDirs(const std::string& pcap_name, const std::string& output_root,
                                     const DeepOptions& options);
    void ProcessMessage(uint8_t message_type, std::span<const std::byte> packet, uint64_t seq_num);
    void ProcessPriceLevelUpdate(std::span<const std::byte> packet, uint64_t seq_num);
};
