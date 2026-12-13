#include <exception>
#include <iostream>
#include <string>
#include <string_view>

#include "processors/tops_processor.h"

namespace {

void PrintUsage(std::ostream& out, std::string_view prog) {
    out << "Usage: " << prog << " <pcap_file>\n"
        << "Options:\n"
        << "  -h, --help    Show this help message and exit\n";
}

}  // namespace

int main(int argc, char* argv[]) {
    const std::string_view prog = (argc > 0 && argv[0] != nullptr && argv[0][0] != '\0') ? argv[0] : "easyiex";

    if (argc == 2) {
        const std::string_view arg = argv[1];
        if (arg == "-h" || arg == "--help") {
            PrintUsage(std::cout, prog);
            return 0;
        }
    } else {
        PrintUsage(std::cerr, prog);
        return 2;
    }

    try {
        TopsProcessor tops_processor{std::string(argv[1])};
        tops_processor.InitialPass();
    } catch (const std::exception& e) {
        std::cerr << prog << ": error: " << e.what() << '\n';
        return 1;
    } catch (...) {
        std::cerr << prog << ": error: unknown exception\n";
        return 1;
    }

    return 0;
}
