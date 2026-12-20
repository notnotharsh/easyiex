#include <unistd.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>

#include "processors/deep_processor.h"
#include "utils/endian_utils.h"

namespace {

class DeepFuzzHarness {
public:
    static constexpr size_t kMaxInputsBeforeReset = 2048;
    static constexpr size_t kMaxBlocksBeforeReset = 16384;

    DeepFuzzHarness()
        : tmp_dir_(std::filesystem::temp_directory_path() / ("easyiex_fuzz_deep_" + std::to_string(getpid()))) {
        std::error_code ec;
        std::filesystem::remove_all(tmp_dir_, ec);
        std::filesystem::create_directories(tmp_dir_);
        InitProcessor();
        // Flush one row before returning so Arrow/Parquet function-local statics
        // (e.g., parquet::default_writer_properties) register their atexit
        // destructors before ~DeepFuzzHarness().
        std::array<std::byte, 40> warmup_trade{};
        warmup_trade[0] = std::byte{38};
        warmup_trade[2] = std::byte{0x54};
        processor_->ProcessPacket(warmup_trade);
        Recycle();
    }

    ~DeepFuzzHarness() {
        processor_.reset();
        std::error_code ec;
        std::filesystem::remove_all(tmp_dir_, ec);
    }

    DeepFuzzHarness(const DeepFuzzHarness&) = delete;
    DeepFuzzHarness& operator=(const DeepFuzzHarness&) = delete;

    void Process(std::span<const std::byte> payload) {
        if (inputs_since_reset_ >= kMaxInputsBeforeReset || blocks_since_reset_ >= kMaxBlocksBeforeReset) {
            Recycle();
        }
        ++inputs_since_reset_;

        if (const auto decoded = DeepProcessor::DecodePriceLevelUpdate(payload, 0, 0)) {
            const auto ticker = Int64ToTicker(decoded->raw_symbol);
            (void)ticker;
        }

        if (payload.size() < 2) {
            processor_->ProcessPacket(payload);
            return;
        }

        size_t offset = 0;
        while (offset + 2 <= payload.size()) {
            const uint16_t message_length = ReadLittleEndian<uint16_t>(payload, offset);
            if (message_length == 0 || message_length > payload.size() - offset - 2) {
                break;
            }
            if (blocks_since_reset_ >= kMaxBlocksBeforeReset) {
                Recycle();
            }
            const std::span<const std::byte> block = payload.subspan(offset, size_t{2} + message_length);
            processor_->ProcessPacket(block);
            offset += size_t{2} + message_length;
            ++blocks_since_reset_;
        }
    }

private:
    void InitProcessor() {
        processor_ = std::make_unique<DeepProcessor>("fuzz_deep.pcap", tmp_dir_.string());
        processor_->SetPriceLevelHandler([](const PriceLevelUpdateMsg& msg) {
            const auto ticker = Int64ToTicker(msg.raw_symbol);
            (void)ticker;
        });
    }

    void Recycle() {
        processor_.reset();
        std::error_code ec;
        std::filesystem::remove_all(tmp_dir_ / "fuzz_deep", ec);
        InitProcessor();
        inputs_since_reset_ = 0;
        blocks_since_reset_ = 0;
    }

    std::filesystem::path tmp_dir_;
    std::unique_ptr<DeepProcessor> processor_;
    size_t inputs_since_reset_ = 0;
    size_t blocks_since_reset_ = 0;
};

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    static DeepFuzzHarness harness;
    harness.Process({reinterpret_cast<const std::byte*>(data), size});
    return 0;
}
