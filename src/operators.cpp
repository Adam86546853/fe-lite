#include "fe_lite.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/strings/str_cat.h"

namespace fe_lite {
namespace {

using Struct = FeatureValue::Struct;
using ObjectList = FeatureValue::ObjectList;
using ObjectListData = FeatureValue::ObjectListData;

Status MakeError(const std::string& code, const std::string& message) {
    return absl::InvalidArgumentError(absl::StrCat(code, ": ", message));
}

int64_t ToInt64(const std::string& s, int64_t fallback = 0) {
    try { return std::stoll(s); } catch (...) { return fallback; }
}

// MurmurHash64A，seed 固定保证跨进程稳定；线上如有历史 seed 需改成线上约定值。
uint64_t MurmurHash64(const void* key, size_t len, uint64_t seed = 0x9747b28cULL) {
    constexpr uint64_t m = 0xc6a4a7935bd1e995ULL;
    constexpr int r = 47;

    uint64_t h = seed ^ (len * m);
    const auto* data = static_cast<const unsigned char*>(key);
    const size_t block_count = len / 8;

    for (size_t i = 0; i < block_count; ++i) {
        uint64_t k = 0;
        std::memcpy(&k, data + i * 8, sizeof(k));
        k *= m;
        k ^= k >> r;
        k *= m;
        h ^= k;
        h *= m;
    }

    const auto* tail = data + block_count * 8;
    switch (len & 7) {
        case 7: h ^= static_cast<uint64_t>(tail[6]) << 48; [[fallthrough]];
        case 6: h ^= static_cast<uint64_t>(tail[5]) << 40; [[fallthrough]];
        case 5: h ^= static_cast<uint64_t>(tail[4]) << 32; [[fallthrough]];
        case 4: h ^= static_cast<uint64_t>(tail[3]) << 24; [[fallthrough]];
        case 3: h ^= static_cast<uint64_t>(tail[2]) << 16; [[fallthrough]];
        case 2: h ^= static_cast<uint64_t>(tail[1]) << 8; [[fallthrough]];
        case 1:
            h ^= static_cast<uint64_t>(tail[0]);
            h *= m;
            [[fallthrough]];
        case 0:
            break;
    }

    h ^= h >> r;
    h *= m;
    h ^= h >> r;
    return h;
}

int64_t HashString(const std::string& s) {
    return static_cast<int64_t>(MurmurHash64(s.data(), s.size()));
}

int64_t HashInt(int64_t v) {
    return static_cast<int64_t>(MurmurHash64(&v, sizeof(v)));
}

class IdentityOperator final : public FeatureOperator {
public:
    // 单输入透传；多输入已经由 ResolveSource 聚合为一个 STRUCT 后传入。
    Status Execute(const FeatureConfig&, FeatureContext&, const std::vector<FeatureValue>& inputs,
                   std::vector<FeatureOutput>& outputs) const override {
        if (inputs.empty()) return MakeError("TYPE_MISMATCH", "identity requires input");
        outputs.push_back({"value", inputs[0]});
        return absl::OkStatus();
    }
};

class HashOperator final : public FeatureOperator {
public:
    // 支持标量和列表 hash；列表输入逐元素 hash，保持顺序。
    Status Execute(const FeatureConfig&, FeatureContext&, const std::vector<FeatureValue>& inputs,
                   std::vector<FeatureOutput>& outputs) const override {
        if (inputs.empty()) return MakeError("TYPE_MISMATCH", "hash requires input");
        const auto& in = inputs[0];
        if (in.type == FeatureValue::Type::Int64) {
            outputs.push_back({"value", FeatureValue::Int(HashInt(std::get<int64_t>(in.data)))});
        } else if (in.type == FeatureValue::Type::String) {
            outputs.push_back({"value", FeatureValue::Int(HashString(std::get<std::string>(in.data)))});
        } else if (in.type == FeatureValue::Type::Int64List) {
            std::vector<int64_t> out;
            for (auto v : std::get<std::vector<int64_t>>(in.data)) out.push_back(HashInt(v));
            outputs.push_back({"value", FeatureValue::IntList(std::move(out))});
        } else if (in.type == FeatureValue::Type::StringList) {
            std::vector<int64_t> out;
            for (const auto& v : std::get<std::vector<std::string>>(in.data)) out.push_back(HashString(v));
            outputs.push_back({"value", FeatureValue::IntList(std::move(out))});
        } else {
            return MakeError("TYPE_MISMATCH", "hash supports int/string/list");
        }
        return absl::OkStatus();
    }
};

class SeqTruncateOperator final : public FeatureOperator {
public:
    // 截断序列。ObjectList 场景保持行对象不拆散，从而保证字段对齐。
    Status Execute(const FeatureConfig& cfg, FeatureContext&, const std::vector<FeatureValue>& inputs,
                   std::vector<FeatureOutput>& outputs) const override {
        if (inputs.empty()) return MakeError("TYPE_MISMATCH", "seq_truncate requires input");
        size_t limit = static_cast<size_t>(ToInt64(cfg.params.count("limit") ? cfg.params.at("limit") : "0"));
        std::string mode = cfg.params.count("mode") ? cfg.params.at("mode") : "tail";
        if (limit == 0) return MakeError("CONFIG_VALIDATE_ERROR", "seq_truncate limit must be positive");
        const auto& in = inputs[0];
        auto slice = [&](size_t n) {
            size_t take = std::min(limit, n);
            return mode == "head" ? std::pair<size_t, size_t>{0, take}
                                  : std::pair<size_t, size_t>{n - take, n};
        };
        if (in.type == FeatureValue::Type::ObjectList) {
            const auto& data = *std::get<std::shared_ptr<ObjectListData>>(in.data);
            const auto& rows = data.rows;
            auto r = slice(rows.size());
            ObjectList out(rows.begin() + static_cast<long>(r.first), rows.begin() + static_cast<long>(r.second));
            outputs.push_back({"value", FeatureValue::ObjectListValue(std::move(out), data.field_types)});
            return absl::OkStatus();
        }
        if (in.type == FeatureValue::Type::Int64List) {
            const auto& xs = std::get<std::vector<int64_t>>(in.data);
            auto r = slice(xs.size());
            outputs.push_back({"value", FeatureValue::IntList({xs.begin() + static_cast<long>(r.first), xs.begin() + static_cast<long>(r.second)})});
            return absl::OkStatus();
        }
        return MakeError("TYPE_MISMATCH", "seq_truncate supports object/int64 list");
    }
};

class SequenceStatsOperator final : public FeatureOperator {
public:
    // 统计数值序列，输出 count/sum/avg 等具名字段。
    Status Execute(const FeatureConfig&, FeatureContext&, const std::vector<FeatureValue>& inputs,
                   std::vector<FeatureOutput>& outputs) const override {
        if (inputs.empty()) return MakeError("TYPE_MISMATCH", "sequence_stats requires input");
        std::vector<double> xs;
        const auto& in = inputs[0];
        if (in.type == FeatureValue::Type::Int64List) {
            for (auto v : std::get<std::vector<int64_t>>(in.data)) xs.push_back(static_cast<double>(v));
        } else if (in.type == FeatureValue::Type::DoubleList) {
            xs = std::get<std::vector<double>>(in.data);
        } else {
            return MakeError("TYPE_MISMATCH", "sequence_stats supports numeric list");
        }
        double sum = 0.0;
        for (auto v : xs) sum += v;
        outputs.push_back({"count", FeatureValue::Int(static_cast<int64_t>(xs.size()))});
        outputs.push_back({"sum", FeatureValue::Double(sum)});
        outputs.push_back({"avg", FeatureValue::Double(xs.empty() ? 0.0 : sum / xs.size())});
        return absl::OkStatus();
    }
};

class TimeGapOperator final : public FeatureOperator {
public:
    // 计算相邻时间差，输入顺序由上游序列保证。
    Status Execute(const FeatureConfig&, FeatureContext&, const std::vector<FeatureValue>& inputs,
                   std::vector<FeatureOutput>& outputs) const override {
        if (inputs.empty() || inputs[0].type != FeatureValue::Type::Int64List) {
            return MakeError("TYPE_MISMATCH", "time_gap requires int64 list");
        }
        const auto& xs = std::get<std::vector<int64_t>>(inputs[0].data);
        std::vector<int64_t> gaps;
        for (size_t i = 1; i < xs.size(); ++i) gaps.push_back(xs[i] - xs[i - 1]);
        outputs.push_back({"value", FeatureValue::IntList(std::move(gaps))});
        return absl::OkStatus();
    }
};

class CrossOperator final : public FeatureOperator {
public:
    // 简单交叉算子：把 STRUCT 字段拼接后 hash。真实线上可替换为稳定格式。
    Status Execute(const FeatureConfig&, FeatureContext&, const std::vector<FeatureValue>& inputs,
                   std::vector<FeatureOutput>& outputs) const override {
        if (inputs.empty() || inputs[0].type != FeatureValue::Type::Struct) {
            return MakeError("TYPE_MISMATCH", "cross requires struct input");
        }
        std::string joined;
        for (const auto& kv : *std::get<std::shared_ptr<Struct>>(inputs[0].data)) {
            if (!joined.empty()) joined += "#";
            joined += kv.first + "=" + kv.second->DebugString();
        }
        outputs.push_back({"value", FeatureValue::Int(HashString(joined))});
        return absl::OkStatus();
    }
};

class ExistsOperator final : public FeatureOperator {
public:
    // 判断输入是否存在且非 Null。
    Status Execute(const FeatureConfig&, FeatureContext&, const std::vector<FeatureValue>& inputs,
                   std::vector<FeatureOutput>& outputs) const override {
        outputs.push_back({"value", FeatureValue::Bool(!inputs.empty() && !inputs[0].isNull())});
        return absl::OkStatus();
    }
};

class CastOperator final : public FeatureOperator {
public:
    // 占位 cast：当前透传，后续可根据 params["to"] 做类型转换。
    Status Execute(const FeatureConfig&, FeatureContext&, const std::vector<FeatureValue>& inputs,
                   std::vector<FeatureOutput>& outputs) const override {
        if (inputs.empty()) return MakeError("TYPE_MISMATCH", "cast requires input");
        outputs.push_back({"value", inputs[0]});
        return absl::OkStatus();
    }
};

}  // namespace

// 注册框架内置算子。业务方可在此之外继续注册自定义算子。
void RegisterBuiltinOperators() {
    auto& r = OperatorRegistry::Instance();
    r.Register("identity", [] { return std::make_unique<IdentityOperator>(); });
    r.Register("hash", [] { return std::make_unique<HashOperator>(); });
    r.Register("seq_truncate", [] { return std::make_unique<SeqTruncateOperator>(); });
    r.Register("sequence_stats", [] { return std::make_unique<SequenceStatsOperator>(); });
    r.Register("time_gap", [] { return std::make_unique<TimeGapOperator>(); });
    r.Register("cross", [] { return std::make_unique<CrossOperator>(); });
    r.Register("exists", [] { return std::make_unique<ExistsOperator>(); });
    r.Register("cast", [] { return std::make_unique<CastOperator>(); });
}

}  // namespace fe_lite
