#include <cstddef>
#include <cstdint>
#include <span>

#include "processors/pcap_processor.h"
#include "utils/endian_utils.h"

namespace {

class DummyProcessor : public PcapProcessor<DummyProcessor> {
public:
    DummyProcessor() : PcapProcessor("") {}
    void ProcessPacket(std::span<const std::byte>) {}
    void WriteToParquet() {}
};

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    std::span<const std::byte> span{reinterpret_cast<const std::byte*>(data), size};
    DummyProcessor proc;
    proc.ProcessFrame(span);
    if (size < 40) return 0;

    auto info = proc.ProcessHeader(span.first(40));
    (void)info.version;
    (void)info.message_count;

    if (size >= 48) {
        int64_t raw_sym = ReadLittleEndian<int64_t>(span, 40);
        auto ticker = Int64ToTicker(raw_sym);
        (void)ticker;
    }
    return 0;
}
