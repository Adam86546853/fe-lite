#include "fe_lite.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#if defined(__APPLE__) || defined(__linux__)
#include <dlfcn.h>
#endif

#include "absl/status/status.h"
#include "absl/strings/ascii.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include <tinyxml2.h>

namespace fe_lite {
namespace {

using Struct = FeatureValue::Struct;
using ObjectList = FeatureValue::ObjectList;
using ObjectListData = FeatureValue::ObjectListData;

constexpr size_t kMaxLatencySamplesPerOperator = 4096;

std::vector<std::string> Split(const std::string& s, char delim);
std::pair<std::string, std::string> SplitOnce(const std::string& s, char delim);
std::vector<std::string> PathParts(const std::string& path);

enum class FeatureScope {
    Request,
    Item,
    Cross
};

// 统一封装业务错误码，便于日志中保留 TYPE_MISMATCH/SOURCE_NOT_FOUND 等信息。
Status MakeError(const std::string& code, const std::string& message) {
    return absl::InvalidArgumentError(absl::StrCat(code, ": ", message));
}

FeatureScope CombineScope(FeatureScope a, FeatureScope b) {
    if (a == FeatureScope::Cross || b == FeatureScope::Cross) return FeatureScope::Cross;
    if (a == FeatureScope::Request && b == FeatureScope::Request) return FeatureScope::Request;
    if (a == FeatureScope::Item && b == FeatureScope::Item) return FeatureScope::Item;
    return FeatureScope::Cross;
}

std::string ScopeName(FeatureScope scope) {
    switch (scope) {
        case FeatureScope::Request: return "request";
        case FeatureScope::Item: return "item";
        case FeatureScope::Cross: return "cross";
    }
    return "unknown";
}

FeatureScope ParseScope(const std::string& raw) {
    if (raw == "request") return FeatureScope::Request;
    if (raw == "item") return FeatureScope::Item;
    if (raw == "cross") return FeatureScope::Cross;
    throw std::runtime_error("CONFIG_VALIDATE_ERROR: invalid scope " + raw);
}

bool CanOverrideScope(FeatureScope inferred, FeatureScope configured) {
    if (inferred == configured) return true;
    if (inferred == FeatureScope::Request) return true;
    if (inferred == FeatureScope::Item && configured == FeatureScope::Cross) return true;
    return false;
}

bool IsReservedRootName(const std::string& name) {
    return name == "request" || name == "item" || name == "items";
}

void ValidateSourcePath(const std::string& path, const std::string& feature_name) {
    if (path.empty()) {
        throw std::runtime_error("CONFIG_VALIDATE_ERROR: empty source path at feature " + feature_name);
    }
    auto parts = PathParts(path);
    for (const auto& part : parts) {
        if (part.empty()) {
            throw std::runtime_error("CONFIG_VALIDATE_ERROR: invalid source path " + path +
                                     " at feature " + feature_name);
        }
    }
}

void ValidateFeatureConfig(const FeatureConfig& cfg) {
    if (cfg.name.empty()) throw std::runtime_error("CONFIG_VALIDATE_ERROR: empty feature name");
    if (cfg.name.find('.') != std::string::npos) {
        throw std::runtime_error("CONFIG_VALIDATE_ERROR: feature name cannot contain dot: " + cfg.name);
    }
    if (IsReservedRootName(cfg.name)) {
        throw std::runtime_error("CONFIG_VALIDATE_ERROR: feature name conflicts with reserved root: " + cfg.name);
    }
    if (cfg.source.empty()) {
        throw std::runtime_error("CONFIG_VALIDATE_ERROR: empty source at feature " + cfg.name);
    }
    if (cfg.type.empty()) {
        throw std::runtime_error("CONFIG_VALIDATE_ERROR: empty operator type at feature " + cfg.name);
    }
    if (!(cfg.on_error == "fail" || cfg.on_error == "skip" ||
          cfg.on_error == "empty" || cfg.on_error == "default" || cfg.on_error.empty())) {
        throw std::runtime_error("CONFIG_VALIDATE_ERROR: invalid on_error " + cfg.on_error +
                                 " at feature " + cfg.name);
    }
    for (const auto& raw : Split(cfg.source, ',')) {
        auto kv = SplitOnce(raw, '=');
        if (!kv.second.empty() && kv.first.empty()) {
            throw std::runtime_error("CONFIG_VALIDATE_ERROR: empty source alias at feature " + cfg.name);
        }
        ValidateSourcePath(kv.second.empty() ? kv.first : kv.second, cfg.name);
    }
}

// 去掉配置属性两端空白，避免 XML 换行/缩进影响解析。
std::string Trim(const std::string& s) {
    return std::string(absl::StripAsciiWhitespace(s));
}

// 使用 Abseil 分隔字符串，用于解析 source、params、slots 这类配置。
std::vector<std::string> Split(const std::string& s, char delim) {
    if (s.empty()) return {};
    std::vector<std::string> out;
    for (absl::string_view part : absl::StrSplit(s, absl::ByChar(delim))) {
        out.push_back(std::string(absl::StripAsciiWhitespace(part)));
    }
    return out;
}

// 只切第一个分隔符，适合 alias=path、key=value。
std::pair<std::string, std::string> SplitOnce(const std::string& s, char delim) {
    auto p = s.find(delim);
    if (p == std::string::npos) return {Trim(s), ""};
    return {Trim(s.substr(0, p)), Trim(s.substr(p + 1))};
}

// 解析 key=value,key=value 格式，当前用于 params、slots、default_value。
std::map<std::string, std::string> ParseKvList(const std::string& s) {
    std::map<std::string, std::string> out;
    if (s.empty()) return out;
    for (const auto& item : Split(s, ',')) {
        if (item.empty()) continue;
        auto kv = SplitOnce(item, '=');
        out[kv.first] = kv.second;
    }
    return out;
}

// 宽松数值转换：配置解析失败时返回 fallback，由上层校验兜底。
int64_t ToInt64(const std::string& s, int64_t fallback = 0) {
    try { return std::stoll(s); } catch (...) { return fallback; }
}

double ToDouble(const std::string& s, double fallback = 0.0) {
    try { return std::stod(s); } catch (...) { return fallback; }
}

// PB/STRUCT 路径统一使用点号分层。
std::vector<std::string> PathParts(const std::string& path) {
    return Split(path, '.');
}

// 当前 FeatureValue 按值复制；后续可针对大对象改成引用计数或 move。
FeatureValue CopyValue(const FeatureValue& v) {
    return v;
}

// 从配置默认值构造 FeatureValue；多输出默认值由调用方逐字段传入。
FeatureValue MakeScalarDefault(const std::string& raw) {
    if (raw.empty()) return FeatureValue::Null();
    bool integral = !raw.empty() &&
        (std::all_of(raw.begin(), raw.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)) || c == '-'; }));
    if (integral) return FeatureValue::Int(ToInt64(raw));
    bool floating = raw.find('.') != std::string::npos;
    if (floating) return FeatureValue::Double(ToDouble(raw));
    if (raw == "true") return FeatureValue::Bool(true);
    if (raw == "false") return FeatureValue::Bool(false);
    if (raw == "[]") return FeatureValue::IntList({});
    return FeatureValue::String(raw);
}

// 判断是否为列表类型，用于多输入 alias=path 的长度一致性校验。
bool IsList(const FeatureValue& v) {
    return v.type == FeatureValue::Type::Int64List ||
           v.type == FeatureValue::Type::DoubleList ||
           v.type == FeatureValue::Type::StringList ||
           v.type == FeatureValue::Type::BoolList ||
           v.type == FeatureValue::Type::ObjectList;
}

size_t ListLen(const FeatureValue& v) {
    switch (v.type) {
        case FeatureValue::Type::Int64List: return std::get<std::vector<int64_t>>(v.data).size();
        case FeatureValue::Type::DoubleList: return std::get<std::vector<double>>(v.data).size();
        case FeatureValue::Type::StringList: return std::get<std::vector<std::string>>(v.data).size();
        case FeatureValue::Type::BoolList: return std::get<std::vector<bool>>(v.data).size();
        case FeatureValue::Type::ObjectList: return std::get<std::shared_ptr<ObjectListData>>(v.data)->rows.size();
        default: return 0;
    }
}

Status ResolvePathInValue(const FeatureValue& base,
                          const std::vector<std::string>& parts,
                          size_t idx,
                          FeatureValue& out);

FeatureValue EmptyListForFieldType(FeatureValue::Type type) {
    switch (type) {
        case FeatureValue::Type::Int64: return FeatureValue::IntList({});
        case FeatureValue::Type::Double: return FeatureValue::DoubleList({});
        case FeatureValue::Type::String: return FeatureValue::StringList({});
        case FeatureValue::Type::Bool: return FeatureValue::BoolList({});
        case FeatureValue::Type::Int64List: return FeatureValue::IntList({});
        case FeatureValue::Type::DoubleList: return FeatureValue::DoubleList({});
        case FeatureValue::Type::StringList: return FeatureValue::StringList({});
        case FeatureValue::Type::BoolList: return FeatureValue::BoolList({});
        case FeatureValue::Type::ObjectList: return FeatureValue::ObjectListValue({});
        default: return FeatureValue::Null();
    }
}

// 将 ObjectList 某个字段的逐行取值聚合为列式列表。
// 例如 [{click_id:1},{click_id:2}] -> [1,2]。
FeatureValue AggregateObjectField(const std::vector<FeatureValue>& vals) {
    if (vals.empty()) return FeatureValue::Null();
    auto t = vals.front().type;
    if (t == FeatureValue::Type::Int64) {
        std::vector<int64_t> v;
        for (const auto& x : vals) v.push_back(std::get<int64_t>(x.data));
        return FeatureValue::IntList(std::move(v));
    }
    if (t == FeatureValue::Type::Double) {
        std::vector<double> v;
        for (const auto& x : vals) v.push_back(std::get<double>(x.data));
        return FeatureValue::DoubleList(std::move(v));
    }
    if (t == FeatureValue::Type::String) {
        std::vector<std::string> v;
        for (const auto& x : vals) v.push_back(std::get<std::string>(x.data));
        return FeatureValue::StringList(std::move(v));
    }
    if (t == FeatureValue::Type::Bool) {
        std::vector<bool> v;
        for (const auto& x : vals) v.push_back(std::get<bool>(x.data));
        return FeatureValue::BoolList(std::move(v));
    }
    if (t == FeatureValue::Type::Struct) {
        ObjectList rows;
        for (const auto& x : vals) rows.push_back(std::get<std::shared_ptr<Struct>>(x.data));
        return FeatureValue::ObjectListValue(std::move(rows));
    }
    return vals.front();
}

// 在 Struct 中继续解析路径的一层。
Status ResolvePathInStruct(const Struct& fields,
                           const std::vector<std::string>& parts,
                           size_t idx,
                           FeatureValue& out) {
    if (idx >= parts.size()) return MakeError("PB_PATH_INVALID", "empty path");
    auto it = fields.find(parts[idx]);
    if (it == fields.end()) {
        return MakeError("SOURCE_NOT_FOUND", "missing field: " + parts[idx]);
    }
    return ResolvePathInValue(*it->second, parts, idx + 1, out);
}

// 在 FeatureValue 上递归解析路径。
// 支持 Struct.field 和 ObjectList.field 两种核心场景。
Status ResolvePathInValue(const FeatureValue& base,
                          const std::vector<std::string>& parts,
                          size_t idx,
                          FeatureValue& out) {
    if (idx >= parts.size()) {
        out = CopyValue(base);
        return absl::OkStatus();
    }
    if (base.type == FeatureValue::Type::Struct) {
        return ResolvePathInStruct(*std::get<std::shared_ptr<Struct>>(base.data), parts, idx, out);
    }
    if (base.type == FeatureValue::Type::ObjectList) {
        const auto& list = *std::get<std::shared_ptr<ObjectListData>>(base.data);
        if (list.rows.empty()) {
            auto it = list.field_types.find(parts[idx]);
            if (it == list.field_types.end()) {
                return MakeError("SOURCE_NOT_FOUND", "missing field in empty object list schema: " + parts[idx]);
            }
            FeatureValue empty = EmptyListForFieldType(it->second);
            if (idx + 1 >= parts.size()) {
                out = std::move(empty);
                return absl::OkStatus();
            }
            return ResolvePathInValue(empty, parts, idx + 1, out);
        }
        std::vector<FeatureValue> vals;
        for (const auto& row : list.rows) {
            FeatureValue field;
            auto st = ResolvePathInStruct(*row, parts, idx, field);
            if (!st.ok()) return st;
            vals.push_back(std::move(field));
        }
        FeatureValue aggr = AggregateObjectField(vals);
        if (idx + 1 >= parts.size()) {
            out = std::move(aggr);
            return absl::OkStatus();
        }
        return ResolvePathInValue(aggr, parts, idx + 1, out);
    }
    return MakeError("PB_PATH_INVALID", "cannot descend into scalar/list");
}

const FeatureValue* FindIntermediate(const FeatureContext& ctx, const std::string& name) {
    auto it = ctx.intermediate.find(name);
    if (it != ctx.intermediate.end()) return &it->second;
    if (ctx.parent) return FindIntermediate(*ctx.parent, name);
    return nullptr;
}

bool IsFeatureSkipped(const FeatureContext& ctx, const std::string& name) {
    auto it = ctx.skipped.find(name);
    if (it != ctx.skipped.end() && it->second) return true;
    return ctx.parent && IsFeatureSkipped(*ctx.parent, name);
}

// 解析单个 source：优先查本地中间结果，再查 request 父上下文，最后从 root 输入解析。
Status ResolveOne(const FeatureContext& ctx, const std::string& source, FeatureValue& out) {
    auto parts = PathParts(source);
    if (parts.empty()) return MakeError("SOURCE_NOT_FOUND", "empty source");
    if (const FeatureValue* intermediate = FindIntermediate(ctx, parts[0])) {
        return ResolvePathInValue(*intermediate, parts, 1, out);
    }
    return ResolvePathInValue(ctx.root, parts, 0, out);
}

// 解析 source。多输入必须使用 alias=path，并聚合成 STRUCT。
// 聚合时会校验 repeated/list 长度一致，保证行级对齐。
Status ResolveSource(const FeatureContext& ctx, const std::string& source, FeatureValue& out) {
    auto inputs = Split(source, ',');
    if (inputs.size() == 1) return ResolveOne(ctx, inputs[0], out);

    Struct fields;
    size_t expected = 0;
    bool have_len = false;
    for (const auto& item : inputs) {
        auto kv = SplitOnce(item, '=');
        if (kv.first.empty() || kv.second.empty()) {
            return MakeError("CONFIG_VALIDATE_ERROR", "multi-source requires alias=path: " + item);
        }
        FeatureValue v;
        auto st = ResolveOne(ctx, kv.second, v);
        if (!st.ok()) return st;
        if (IsList(v)) {
            size_t n = ListLen(v);
            if (!have_len) {
                expected = n;
                have_len = true;
            } else if (expected != n) {
                return MakeError("TYPE_MISMATCH", "multi-source list length mismatch");
            }
        }
        fields[kv.first] = std::make_shared<FeatureValue>(std::move(v));
    }
    out = FeatureValue::StructValue(std::move(fields));
    return absl::OkStatus();
}

// 根据单输出/多输出配置写入 intermediate 和最终 outputs。
// 单输出使用 cfg.name 保存；多输出保存为 cfg.name 下的 STRUCT。
void SaveOutputs(FeatureContext& ctx, const FeatureConfig& cfg, const std::vector<FeatureOutput>& outs) {
    if (outs.empty()) return;
    if (outs.size() == 1 && outs[0].name == "value") {
        ctx.intermediate[cfg.name] = outs[0].value;
        if (!cfg.slot.empty()) ctx.outputs.push_back({cfg.name, cfg.slot, outs[0].value});
        return;
    }
    Struct fields;
    for (const auto& o : outs) {
        fields[o.name] = std::make_shared<FeatureValue>(o.value);
        auto it = cfg.slots.find(o.name);
        if (it != cfg.slots.end()) ctx.outputs.push_back({cfg.name + "." + o.name, it->second, o.value});
    }
    ctx.intermediate[cfg.name] = FeatureValue::StructValue(std::move(fields));
}

// 从 source 中抽取 DAG 依赖：source 首段命中特征名则视为依赖。
std::vector<std::string> SourceDeps(const std::string& source, const std::unordered_set<std::string>& names) {
    std::vector<std::string> deps;
    for (const auto& raw : Split(source, ',')) {
        auto kv = SplitOnce(raw, '=');
        std::string path = kv.second.empty() ? kv.first : kv.second;
        auto first = SplitOnce(path, '.').first;
        if (names.count(first)) deps.push_back(first);
    }
    std::sort(deps.begin(), deps.end());
    deps.erase(std::unique(deps.begin(), deps.end()), deps.end());
    return deps;
}

FeatureScope DirectScopeFromSource(const std::string& source, const std::unordered_set<std::string>& names) {
    FeatureScope scope = FeatureScope::Request;
    bool has_direct_scope = false;
    for (const auto& raw : Split(source, ',')) {
        auto kv = SplitOnce(raw, '=');
        std::string path = kv.second.empty() ? kv.first : kv.second;
        auto first = SplitOnce(path, '.').first;
        if (first.empty() || names.count(first)) continue;
        FeatureScope current = FeatureScope::Request;
        if (first == "item") {
            current = FeatureScope::Item;
        } else if (first == "request" || first == "items") {
            current = FeatureScope::Request;
        } else {
            // 兼容直接从 root 取字段的旧配置，默认认为它是请求级输入。
            current = FeatureScope::Request;
        }
        scope = has_direct_scope ? CombineScope(scope, current) : current;
        has_direct_scope = true;
    }
    return scope;
}

FeatureScope ApplyConfiguredScope(const FeatureConfig& cfg, FeatureScope inferred) {
    if (cfg.scope.empty()) return inferred;
    FeatureScope configured = ParseScope(cfg.scope);
    if (!CanOverrideScope(inferred, configured)) {
        throw std::runtime_error("CONFIG_VALIDATE_ERROR: feature " + cfg.name +
                                 " auto scope is " + ScopeName(inferred) +
                                 ", cannot override to " + ScopeName(configured));
    }
    return configured;
}

std::vector<FeatureConfig> TopoSortConfigs(
    const std::vector<FeatureConfig>& configs,
    const std::unordered_map<std::string, std::vector<std::string>>& deps) {
    std::vector<FeatureConfig> ordered;
    std::unordered_set<std::string> done;
    ordered.reserve(configs.size());
    while (ordered.size() < configs.size()) {
        bool progressed = false;
        for (const auto& cfg : configs) {
            if (done.count(cfg.name)) continue;
            bool ready = true;
            auto it = deps.find(cfg.name);
            if (it != deps.end()) {
                for (const auto& d : it->second) {
                    if (!done.count(d)) {
                        ready = false;
                        break;
                    }
                }
            }
            if (!ready) continue;
            ordered.push_back(cfg);
            done.insert(cfg.name);
            progressed = true;
        }
        if (!progressed) throw std::runtime_error("DEPENDENCY_CYCLE or unresolved dependency");
    }
    return ordered;
}

void BuildExecutionPlan(const std::vector<FeatureConfig>& configs,
                        std::vector<FeatureConfig>& all_configs,
                        std::vector<FeatureConfig>& request_configs,
                        std::vector<FeatureConfig>& item_configs) {
    std::unordered_set<std::string> names;
    std::unordered_set<std::string> slots;
    for (const auto& cfg : configs) {
        ValidateFeatureConfig(cfg);
        if (!names.insert(cfg.name).second) {
            throw std::runtime_error("CONFIG_VALIDATE_ERROR: duplicate feature name " + cfg.name);
        }
        if (!cfg.slot.empty() && !cfg.slots.empty()) {
            throw std::runtime_error("CONFIG_VALIDATE_ERROR: feature cannot configure both slot and slots: " + cfg.name);
        }
        if (!cfg.slot.empty() && !slots.insert(cfg.slot).second) {
            throw std::runtime_error("CONFIG_VALIDATE_ERROR: duplicate slot " + cfg.slot + " at feature " + cfg.name);
        }
        for (const auto& kv : cfg.slots) {
            if (kv.second.empty()) {
                throw std::runtime_error("CONFIG_VALIDATE_ERROR: empty slot for output " + kv.first +
                                         " at feature " + cfg.name);
            }
            if (!slots.insert(kv.second).second) {
                throw std::runtime_error("CONFIG_VALIDATE_ERROR: duplicate slot " + kv.second +
                                         " at feature " + cfg.name);
            }
            if (cfg.on_error == "default" && !cfg.default_values.empty() && !cfg.default_values.count(kv.first)) {
                throw std::runtime_error("CONFIG_VALIDATE_ERROR: missing default value for output " + kv.first +
                                         " at feature " + cfg.name);
            }
        }
    }

    std::unordered_map<std::string, std::vector<std::string>> deps;
    for (const auto& cfg : configs) deps[cfg.name] = SourceDeps(cfg.source, names);

    all_configs = TopoSortConfigs(configs, deps);
    request_configs.clear();
    item_configs.clear();

    std::unordered_map<std::string, FeatureScope> scopes;
    std::vector<FeatureConfig> planned_all;
    planned_all.reserve(all_configs.size());
    for (auto cfg : all_configs) {
        FeatureScope inferred = DirectScopeFromSource(cfg.source, names);
        for (const auto& d : deps[cfg.name]) {
            inferred = CombineScope(inferred, scopes.at(d));
        }
        FeatureScope final_scope = ApplyConfiguredScope(cfg, inferred);
        scopes[cfg.name] = final_scope;
        cfg.scope = ScopeName(final_scope);
        if (final_scope == FeatureScope::Request) {
            request_configs.push_back(std::move(cfg));
        } else {
            item_configs.push_back(std::move(cfg));
        }
        planned_all.push_back(final_scope == FeatureScope::Request ? request_configs.back() : item_configs.back());
    }
    all_configs = std::move(planned_all);
}

std::unordered_map<std::string, std::shared_ptr<FeatureOperator>> BuildOperators(
    const std::vector<FeatureConfig>& configs) {
    std::unordered_map<std::string, std::shared_ptr<FeatureOperator>> operators;
    for (const auto& cfg : configs) {
        auto op = OperatorRegistry::Instance().Create(cfg.type);
        if (!op) {
            throw std::runtime_error("OPERATOR_NOT_FOUND: " + cfg.type + " at feature " + cfg.name);
        }
        auto st = op->Init(cfg);
        if (!st.ok()) {
            throw std::runtime_error(std::string(st.message()) + " during Init at feature " + cfg.name);
        }
        operators[cfg.name] = std::shared_ptr<FeatureOperator>(std::move(op));
    }
    return operators;
}

}  // namespace

// 以下是一组 FeatureValue 工厂函数，减少调用方直接操作 variant 的复杂度。
FeatureValue FeatureValue::Null() { return {}; }
FeatureValue FeatureValue::Int(int64_t v) { FeatureValue x; x.type = Type::Int64; x.data = v; return x; }
FeatureValue FeatureValue::Double(double v) { FeatureValue x; x.type = Type::Double; x.data = v; return x; }
FeatureValue FeatureValue::String(std::string v) { FeatureValue x; x.type = Type::String; x.data = std::move(v); return x; }
FeatureValue FeatureValue::Bool(bool v) { FeatureValue x; x.type = Type::Bool; x.data = v; return x; }
FeatureValue FeatureValue::IntList(std::vector<int64_t> v) { FeatureValue x; x.type = Type::Int64List; x.data = std::move(v); return x; }
FeatureValue FeatureValue::DoubleList(std::vector<double> v) { FeatureValue x; x.type = Type::DoubleList; x.data = std::move(v); return x; }
FeatureValue FeatureValue::StringList(std::vector<std::string> v) { FeatureValue x; x.type = Type::StringList; x.data = std::move(v); return x; }
FeatureValue FeatureValue::BoolList(std::vector<bool> v) { FeatureValue x; x.type = Type::BoolList; x.data = std::move(v); return x; }
FeatureValue FeatureValue::StructValue(Struct fields) {
    FeatureValue x; x.type = Type::Struct; x.data = std::make_shared<Struct>(std::move(fields)); return x;
}
FeatureValue FeatureValue::ObjectListValue(ObjectList rows, std::map<std::string, Type> field_types) {
    auto value = std::make_shared<ObjectListData>();
    value->rows = std::move(rows);
    value->field_types = std::move(field_types);
    FeatureValue x; x.type = Type::ObjectList; x.data = std::move(value); return x;
}
bool FeatureValue::isNull() const { return type == Type::Null; }

// 调试输出，只打印摘要；线上日志应避免输出敏感数据全量。
std::string FeatureValue::DebugString() const {
    std::ostringstream os;
    switch (type) {
        case Type::Null: return "null";
        case Type::Int64: return std::to_string(std::get<int64_t>(data));
        case Type::Double: return std::to_string(std::get<double>(data));
        case Type::String: return std::get<std::string>(data);
        case Type::Bool: return std::get<bool>(data) ? "true" : "false";
        case Type::Int64List: {
            os << "[";
            const auto& v = std::get<std::vector<int64_t>>(data);
            for (size_t i = 0; i < v.size(); ++i) { if (i) os << ","; os << v[i]; }
            os << "]";
            return os.str();
        }
        case Type::DoubleList: {
            os << "[";
            const auto& v = std::get<std::vector<double>>(data);
            for (size_t i = 0; i < v.size(); ++i) { if (i) os << ","; os << v[i]; }
            os << "]";
            return os.str();
        }
        case Type::StringList: {
            os << "[";
            const auto& v = std::get<std::vector<std::string>>(data);
            for (size_t i = 0; i < v.size(); ++i) { if (i) os << ","; os << v[i]; }
            os << "]";
            return os.str();
        }
        case Type::BoolList: return "bool_list";
        case Type::Struct: return "struct";
        case Type::ObjectList: return "object_list(" + std::to_string(std::get<std::shared_ptr<ObjectListData>>(data)->rows.size()) + ")";
    }
    return "";
}

// 单例注册中心，方便业务 so 在初始化阶段注册算子。
Status FeatureOperator::Init(const FeatureConfig&) {
    return absl::OkStatus();
}

OperatorRegistry& OperatorRegistry::Instance() {
    static OperatorRegistry registry;
    return registry;
}

void OperatorRegistry::Register(const std::string& type, Factory factory) {
    std::lock_guard<std::mutex> lock(mu_);
    factories_[type] = std::move(factory);
}

std::unique_ptr<FeatureOperator> OperatorRegistry::Create(const std::string& type) const {
    Factory factory;
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = factories_.find(type);
        if (it == factories_.end()) return nullptr;
        factory = it->second;
    }
    return factory();
}

Status OperatorRegistry::LoadPlugin(const std::string& path) {
#if defined(__APPLE__) || defined(__linux__)
    void* handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        return MakeError("PLUGIN_LOAD_ERROR", dlerror() ? dlerror() : path);
    }
    using RegisterFn = void (*)(OperatorRegistry*);
    auto* symbol = dlsym(handle, "RegisterFeLiteOperators");
    if (!symbol) {
        dlclose(handle);
        return MakeError("PLUGIN_SYMBOL_NOT_FOUND", "RegisterFeLiteOperators in " + path);
    }
    auto register_fn = reinterpret_cast<RegisterFn>(symbol);
    register_fn(this);
    {
        std::lock_guard<std::mutex> lock(mu_);
        plugin_handles_.push_back(handle);
    }
    return absl::OkStatus();
#else
    return MakeError("PLUGIN_UNSUPPORTED", "dynamic loading is unsupported on this platform");
#endif
}

// 使用 tinyxml2 解析 XML 配置；相比手写解析，可以正确处理转义、空白和错误定位。
std::vector<FeatureConfig> LoadConfigXml(const std::string& xml) {
    std::vector<FeatureConfig> out;
    tinyxml2::XMLDocument doc;
    auto err = doc.Parse(xml.c_str(), xml.size());
    if (err != tinyxml2::XML_SUCCESS) {
        throw std::runtime_error(std::string("CONFIG_PARSE_ERROR: ") + doc.ErrorStr());
    }

    const auto* root = doc.FirstChildElement("fe_config");
    if (!root) root = doc.RootElement();
    if (!root) {
        throw std::runtime_error("CONFIG_PARSE_ERROR: empty xml");
    }

    for (const auto* elem = root->FirstChildElement("feature");
         elem != nullptr;
         elem = elem->NextSiblingElement("feature")) {
        FeatureConfig cfg;
        cfg.order = out.size();

        if (const char* v = elem->Attribute("name")) cfg.name = v;
        if (const char* v = elem->Attribute("source")) cfg.source = v;
        if (const char* v = elem->Attribute("type")) cfg.type = v;
        if (const char* v = elem->Attribute("slot")) cfg.slot = v;
        if (const char* v = elem->Attribute("slots")) cfg.slots = ParseKvList(v);
        if (const char* v = elem->Attribute("params")) cfg.params = ParseKvList(v);
        if (const char* v = elem->Attribute("default_value")) cfg.default_values = ParseKvList(v);
        if (const char* v = elem->Attribute("on_error")) cfg.on_error = v;
        if (const char* v = elem->Attribute("scope")) cfg.scope = v;
        if (const char* v = elem->Attribute("enable")) cfg.enable = (std::string(v) != "false");

        out.push_back(std::move(cfg));
    }
    return out;
}

void SortOutputs(std::vector<ExtractedFeature>& outputs) {
    std::sort(outputs.begin(), outputs.end(), [](const auto& a, const auto& b) {
        return a.slot < b.slot;
    });
}

std::unordered_set<std::string> FeatureNames(const std::vector<FeatureConfig>& configs) {
    std::unordered_set<std::string> names;
    for (const auto& cfg : configs) names.insert(cfg.name);
    return names;
}

void RecordOperatorCall(
    std::unordered_map<std::string, FeatureExtractor::OperatorMetricsState>& metrics,
    std::mutex& mu,
    const FeatureConfig& cfg,
    uint64_t latency_us,
    bool error) {
    std::lock_guard<std::mutex> lock(mu);
    auto& state = metrics[cfg.name];
    state.operator_type = cfg.type;
    ++state.call_count;
    if (error) ++state.error_count;
    state.total_latency_us += latency_us;
    if (state.latency_samples_us.size() < kMaxLatencySamplesPerOperator) {
        state.latency_samples_us.push_back(latency_us);
    }
}

void RecordOperatorDefault(
    std::unordered_map<std::string, FeatureExtractor::OperatorMetricsState>& metrics,
    std::mutex& mu,
    const FeatureConfig& cfg) {
    std::lock_guard<std::mutex> lock(mu);
    auto& state = metrics[cfg.name];
    state.operator_type = cfg.type;
    ++state.default_count;
}

// 执行一组已经拓扑排序的 feature。pre_done 用于表示父 request scope 中已经完成的依赖。
void ExecuteConfigs(const std::vector<FeatureConfig>& configs,
                    const std::vector<FeatureConfig>& all_configs,
                    const std::unordered_map<std::string, std::shared_ptr<FeatureOperator>>& operators,
                    std::unordered_map<std::string, FeatureExtractor::OperatorMetricsState>& metrics,
                    std::mutex& metrics_mu,
                    bool enable_operator_metrics,
                    FeatureContext& ctx,
                    const std::unordered_set<std::string>& pre_done = {}) {
    auto names = FeatureNames(all_configs);
    std::unordered_map<std::string, std::vector<std::string>> deps;
    for (const auto& cfg : configs) deps[cfg.name] = SourceDeps(cfg.source, names);

    std::unordered_set<std::string> done = pre_done;
    size_t completed = 0;
    while (completed < configs.size()) {
        bool progressed = false;
        for (const auto& cfg : configs) {
            if (done.count(cfg.name) || !cfg.enable) {
                if (!cfg.enable && !done.count(cfg.name)) {
                    done.insert(cfg.name);
                    ++completed;
                    progressed = true;
                }
                continue;
            }
            bool ready = true;
            bool upstream_skipped = false;
            for (const auto& d : deps[cfg.name]) {
                if (!done.count(d)) ready = false;
                if (IsFeatureSkipped(ctx, d)) upstream_skipped = true;
            }
            if (!ready) continue;
            progressed = true;
            done.insert(cfg.name);
            ++completed;
            if (upstream_skipped) {
                ctx.skipped[cfg.name] = true;
                ++ctx.stats.skipped_count;
                continue;
            }

            FeatureValue input;
            std::vector<FeatureOutput> outs;
            Status st;
            try {
                st = ResolveSource(ctx, cfg.source, input);
            } catch (const std::exception& e) {
                st = MakeError("SOURCE_RESOLVE_EXCEPTION", e.what());
            } catch (...) {
                st = MakeError("SOURCE_RESOLVE_EXCEPTION", "unknown exception");
            }

            if (st.ok()) {
                uint64_t latency_us = 0;
                bool operator_called = false;
                try {
                    auto op_it = operators.find(cfg.name);
                    if (op_it == operators.end() || !op_it->second) {
                        st = MakeError("OPERATOR_NOT_FOUND", cfg.type + " at feature " + cfg.name);
                    } else {
                        operator_called = true;
                        auto start = std::chrono::steady_clock::now();
                        st = op_it->second->Execute(cfg, ctx, {input}, outs);
                        auto end = std::chrono::steady_clock::now();
                        latency_us = static_cast<uint64_t>(
                            std::chrono::duration_cast<std::chrono::microseconds>(end - start).count());
                    }
                } catch (const std::exception& e) {
                    st = MakeError("OPERATOR_EXCEPTION", e.what());
                } catch (...) {
                    st = MakeError("OPERATOR_EXCEPTION", "unknown exception");
                }
                if (enable_operator_metrics && operator_called) {
                    RecordOperatorCall(metrics, metrics_mu, cfg, latency_us, !st.ok());
                }
            }

            if (!st.ok()) {
                // 算子如果先写了部分输出再返回错误，错误策略应完全接管输出。
                outs.clear();
                ++ctx.stats.feature_error_count;
                if (cfg.on_error == "skip") {
                    ctx.skipped[cfg.name] = true;
                    ++ctx.stats.skipped_count;
                    continue;
                }
                if (cfg.on_error == "empty") {
                    outs.push_back({"value", FeatureValue::Null()});
                    ++ctx.stats.empty_count;
                } else if (cfg.on_error == "default") {
                    if (cfg.default_values.empty()) {
                        outs.push_back({"value", FeatureValue::Null()});
                    } else if (cfg.default_values.size() == 1 && cfg.slots.empty()) {
                        outs.push_back({"value", MakeScalarDefault(cfg.default_values.begin()->second)});
                    } else {
                        for (const auto& kv : cfg.default_values) outs.push_back({kv.first, MakeScalarDefault(kv.second)});
                    }
                    ++ctx.stats.default_count;
                    if (enable_operator_metrics) RecordOperatorDefault(metrics, metrics_mu, cfg);
                } else if (cfg.on_error == "fail" || cfg.on_error.empty()) {
                    throw std::runtime_error(std::string(st.message()) + " at feature " + cfg.name);
                } else {
                    throw std::runtime_error("CONFIG_VALIDATE_ERROR: invalid on_error " +
                                             cfg.on_error + " at feature " + cfg.name +
                                             ", original error: " + std::string(st.message()));
                }
            }
            SaveOutputs(ctx, cfg, outs);
        }
        if (!progressed) throw std::runtime_error("DEPENDENCY_CYCLE or unresolved dependency");
    }
    SortOutputs(ctx.outputs);
}

FeatureExtractor::FeatureExtractor(std::vector<FeatureConfig> configs) {
    BuildExecutionPlan(configs, configs_, request_configs_, item_configs_);
    operators_ = BuildOperators(configs_);
}

// 单 root 抽取：用于非广告展开场景，仍按完整 DAG 执行全部配置。
ExtractResponse FeatureExtractor::Run(const FeatureValue& root, const RunOptions& options) const {
    FeatureContext ctx;
    ctx.root = root;
    ExecuteConfigs(configs_, configs_, operators_, operator_metrics_, operator_metrics_mu_,
                   options.enable_operator_metrics, ctx);
    return {ctx.outputs};
}

SampleResponse FeatureExtractor::RunSamples(const FeatureValue& request_root,
                                            const std::string& item_list_path,
                                            const RunOptions& options) const {
    // 先从请求中取出 repeated 广告列表，再逐个 item 构造样本 root。
    FeatureContext raw_request_ctx;
    raw_request_ctx.root = request_root;
    FeatureValue item_list;
    auto st = ResolveOne(raw_request_ctx, item_list_path, item_list);
    if (!st.ok() || item_list.type != FeatureValue::Type::ObjectList) {
        throw std::runtime_error("item_list_path must resolve to ObjectList: " + item_list_path);
    }

    // request scope 只执行一次:
    // request.xxx -> 整个 FeRequest
    // items.xxx   -> 全量广告列表，等效于 item_list_path.xxx
    Struct request_scope_root;
    request_scope_root["request"] = std::make_shared<FeatureValue>(request_root);
    request_scope_root["items"] = std::make_shared<FeatureValue>(item_list);
    auto build_request_ctx = [&] {
        auto ctx = std::make_shared<FeatureContext>();
        ctx->root = FeatureValue::StructValue(std::move(request_scope_root));
        ExecuteConfigs(request_configs_, configs_, operators_, operator_metrics_, operator_metrics_mu_,
                       options.enable_operator_metrics, *ctx);
        return ctx;
    };

    std::shared_ptr<FeatureContext> request_ctx;
    if (options.enable_request_cache && !options.request_cache_key.empty()) {
        {
            std::lock_guard<std::mutex> lock(request_cache_mu_);
            auto it = request_cache_.find(options.request_cache_key);
            if (it != request_cache_.end()) request_ctx = it->second;
        }
        if (!request_ctx) {
            request_ctx = build_request_ctx();
            std::lock_guard<std::mutex> lock(request_cache_mu_);
            request_cache_[options.request_cache_key] = request_ctx;
        }
    } else {
        request_ctx = build_request_ctx();
    }

    std::unordered_set<std::string> request_done;
    for (const auto& cfg : request_configs_) request_done.insert(cfg.name);

    const auto& rows = std::get<std::shared_ptr<ObjectListData>>(item_list.data)->rows;
    auto build_sample = [&](size_t i) {
        // 每条样本的 root:
        // request.xxx -> 整个 FeRequest，例如 request.user_feature.app_id
        // item.xxx    -> 当前广告，等效于 item_list_path[i].xxx
        // items.xxx   -> 全量广告列表，等效于 item_list_path.xxx
        //
        // 以 item_list_path=user_action.user_action_item_info 为例:
        // item.item_id  = request.user_action.user_action_item_info[i].item_id
        // items.item_id = request.user_action.user_action_item_info.item_id，返回所有广告 item_id 列表
        Struct sample_root;
        sample_root["request"] = std::make_shared<FeatureValue>(request_root);
        sample_root["item"] = std::make_shared<FeatureValue>(FeatureValue::StructValue(*rows[i]));
        sample_root["items"] = std::make_shared<FeatureValue>(item_list);

        ExtractSample sample;
        sample.item_index = i;
        auto item_id = rows[i]->find("item_id");
        if (item_id != rows[i]->end() && item_id->second->type == FeatureValue::Type::Int64) {
            sample.item_id = std::get<int64_t>(item_id->second->data);
        }

        FeatureContext item_ctx;
        item_ctx.root = FeatureValue::StructValue(std::move(sample_root));
        item_ctx.parent = request_ctx.get();
        item_ctx.outputs = request_ctx->outputs;
        ExecuteConfigs(item_configs_, configs_, operators_, operator_metrics_, operator_metrics_mu_,
                       options.enable_operator_metrics, item_ctx, request_done);
        sample.response = {std::move(item_ctx.outputs)};
        return sample;
    };

    SampleResponse response;
    response.samples.resize(rows.size());
    if (!options.enable_item_parallel ||
        rows.size() < options.item_parallel_threshold ||
        item_configs_.empty()) {
        for (size_t i = 0; i < rows.size(); ++i) response.samples[i] = build_sample(i);
    } else {
        unsigned hw = std::thread::hardware_concurrency();
        size_t default_workers = static_cast<size_t>(hw == 0 ? 4 : hw);
        size_t configured_workers = options.max_item_workers == 0 ? default_workers : options.max_item_workers;
        size_t worker_count = std::max<size_t>(1, std::min(rows.size(), configured_workers));
        std::atomic<size_t> next{0};
        std::vector<std::thread> workers;
        workers.reserve(worker_count);
        std::mutex error_mu;
        std::exception_ptr first_error;
        for (size_t w = 0; w < worker_count; ++w) {
            workers.emplace_back([&] {
                while (true) {
                    {
                        std::lock_guard<std::mutex> lock(error_mu);
                        if (first_error) return;
                    }
                    size_t i = next.fetch_add(1);
                    if (i >= rows.size()) return;
                    try {
                        response.samples[i] = build_sample(i);
                    } catch (...) {
                        std::lock_guard<std::mutex> lock(error_mu);
                        if (!first_error) first_error = std::current_exception();
                        return;
                    }
                }
            });
        }
        for (auto& worker : workers) worker.join();
        if (first_error) std::rethrow_exception(first_error);
    }
    return response;
}

BatchResponse FeatureExtractor::RunBatch(const std::vector<FeatureValue>& request_roots,
                                         const std::string& item_list_path,
                                         const RunOptions& options) const {
    BatchResponse batch;
    batch.responses.reserve(request_roots.size());
    for (const auto& request_root : request_roots) {
        batch.responses.push_back(RunSamples(request_root, item_list_path, options));
    }
    return batch;
}

std::unordered_map<std::string, OperatorMetrics> FeatureExtractor::GetOperatorMetricsSnapshot() const {
    std::unordered_map<std::string, OperatorMetrics> snapshot;
    std::lock_guard<std::mutex> lock(operator_metrics_mu_);
    for (const auto& kv : operator_metrics_) {
        const auto& state = kv.second;
        OperatorMetrics metrics;
        metrics.operator_type = state.operator_type;
        metrics.call_count = state.call_count;
        metrics.error_count = state.error_count;
        metrics.default_count = state.default_count;
        metrics.avg_latency_us = state.call_count == 0
            ? 0.0
            : static_cast<double>(state.total_latency_us) / static_cast<double>(state.call_count);
        auto samples = state.latency_samples_us;
        if (!samples.empty()) {
            std::sort(samples.begin(), samples.end());
            size_t idx = static_cast<size_t>(0.99 * static_cast<double>(samples.size() - 1));
            metrics.p99_latency_us = samples[idx];
        }
        snapshot[kv.first] = metrics;
    }
    return snapshot;
}

}  // namespace fe_lite
