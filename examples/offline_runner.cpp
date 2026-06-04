#include "fe_lite.h"
#include "fe_lite.pb.h"
#include "fe_lite_protobuf.h"

#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

namespace {

std::string ReadAll(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("failed to open " + path);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

void PrintSamples(const fe_lite::SampleResponse& samples) {
    for (const auto& sample : samples.samples) {
        std::cout << "sample item_index=" << sample.item_index << " item_id=" << sample.item_id << "\n";
        for (const auto& f : sample.response.features) {
            std::cout << "  " << f.slot << " " << f.name << " = " << f.value.DebugString() << "\n";
        }
    }
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 4) {
        std::cerr << "usage: " << argv[0] << " <config.xml> <request.pb> <item_list_path>\n";
        return 2;
    }

    try {
        fe_lite::RegisterBuiltinOperators();

        const std::string xml = ReadAll(argv[1]);
        const std::string payload = ReadAll(argv[2]);
        const std::string item_list_path = argv[3];

        fe_lite::pb::FeRequest req;
        if (!req.ParseFromString(payload)) {
            std::cerr << "failed to parse FeRequest protobuf: " << argv[2] << "\n";
            return 3;
        }

        fe_lite::FeatureExtractor extractor(fe_lite::LoadConfigXml(xml));
        PrintSamples(extractor.RunSamples(fe_lite::FromProtoMessage(req), item_list_path));
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << "\n";
        return 1;
    }
}
