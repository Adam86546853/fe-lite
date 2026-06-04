#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

#include "absl/status/status.h"

namespace fe_lite {

// 统一状态返回；使用 Abseil Status 承载算子和解析器错误。
using Status = absl::Status;

// 统一特征值容器。当前用 Struct/ObjectList 模拟 PB message/repeated message；
// 线上接入 Protobuf 时，SourceResolver 可把反射结果转换成这些类型。
struct FeatureValue {
    enum class Type {
        Null,
        Int64,
        Double,
        String,
        Bool,
        Int64List,
        DoubleList,
        StringList,
        BoolList,
        Struct,
        ObjectList
    };

    using Ptr = std::shared_ptr<FeatureValue>;
    using Struct = std::map<std::string, Ptr>;
    using ObjectList = std::vector<std::shared_ptr<Struct>>;
    struct ObjectListData {
        ObjectList rows;
        std::map<std::string, Type> field_types;
    };

    Type type = Type::Null;
    std::variant<std::monostate,
                 int64_t,
                 double,
                 std::string,
                 bool,
                 std::vector<int64_t>,
                 std::vector<double>,
                 std::vector<std::string>,
                 std::vector<bool>,
                 std::shared_ptr<Struct>,
                 std::shared_ptr<ObjectListData>> data;

    static FeatureValue Null();
    static FeatureValue Int(int64_t v);
    static FeatureValue Double(double v);
    static FeatureValue String(std::string v);
    static FeatureValue Bool(bool v);
    static FeatureValue IntList(std::vector<int64_t> v);
    static FeatureValue DoubleList(std::vector<double> v);
    static FeatureValue StringList(std::vector<std::string> v);
    static FeatureValue BoolList(std::vector<bool> v);
    static FeatureValue StructValue(Struct fields);
    static FeatureValue ObjectListValue(ObjectList rows, std::map<std::string, Type> field_types = {});

    bool isNull() const;
    std::string DebugString() const;
};

// 算子输出项。多输出算子通过 name 标识 count/sum/avg 等字段。
struct FeatureOutput {
    std::string name;
    FeatureValue value;
};

// 单个 feature 的配置，对应 XML 中一条 <feature .../>。
struct FeatureConfig {
    std::string name;
    std::string source;
    std::string type;
    std::string slot;
    std::map<std::string, std::string> slots;
    std::map<std::string, std::string> params;
    std::map<std::string, std::string> default_values;
    std::string on_error = "fail";
    std::string scope;
    bool enable = true;
    size_t order = 0;
};

// 最终写入 ExtractResponse 的特征。
struct ExtractedFeature {
    std::string name;
    std::string slot;
    FeatureValue value;
};

// 抽取响应；线上可在这里适配真实 PB ExtractResponse。
struct ExtractResponse {
    std::vector<ExtractedFeature> features;
};

// 展开后的单条样本：一个请求中的用户/context 特征 + 当前 item 特征。
struct ExtractSample {
    size_t item_index = 0;
    int64_t item_id = 0;
    ExtractResponse response;
};

struct SampleResponse {
    std::vector<ExtractSample> samples;
};

struct BatchResponse {
    std::vector<SampleResponse> responses;
};

struct RunOptions {
    bool enable_request_cache = false;
    bool enable_operator_metrics = false;
    bool enable_item_parallel = true;
    size_t item_parallel_threshold = 64;
    size_t max_item_workers = 0;
    std::string request_cache_key;
};

struct ExecutionStats {
    size_t feature_error_count = 0;
    size_t skipped_count = 0;
    size_t default_count = 0;
    size_t empty_count = 0;
};

struct OperatorMetrics {
    std::string operator_type;
    uint64_t call_count = 0;
    uint64_t error_count = 0;
    uint64_t default_count = 0;
    double avg_latency_us = 0.0;
    uint64_t p99_latency_us = 0;
};

// 单次请求的运行上下文，保存 root 输入、中间结果、跳过状态和最终输出。
struct FeatureContext {
    FeatureValue root;
    const FeatureContext* parent = nullptr;
    std::unordered_map<std::string, FeatureValue> intermediate;
    std::unordered_map<std::string, bool> skipped;
    std::vector<ExtractedFeature> outputs;
    ExecutionStats stats;
};

// 算子接口。新增算子只需实现 Execute 并注册到 OperatorRegistry。
class FeatureOperator {
public:
    virtual ~FeatureOperator() = default;
    virtual Status Init(const FeatureConfig& cfg);
    virtual Status Execute(const FeatureConfig& cfg,
                           FeatureContext& ctx,
                           const std::vector<FeatureValue>& inputs,
                           std::vector<FeatureOutput>& outputs) const = 0;
};

// 算子注册中心。线上可把算子编译进 so 后在初始化时注册。
class OperatorRegistry {
public:
    using Factory = std::function<std::unique_ptr<FeatureOperator>()>;

    static OperatorRegistry& Instance();
    void Register(const std::string& type, Factory factory);
    std::unique_ptr<FeatureOperator> Create(const std::string& type) const;
    Status LoadPlugin(const std::string& path);

private:
    std::unordered_map<std::string, Factory> factories_;
    std::vector<void*> plugin_handles_;
    mutable std::mutex mu_;
};

// XML 配置加载器；使用 tinyxml2 解析 <feature .../> 属性。
std::vector<FeatureConfig> LoadConfigXml(const std::string& xml);

// 注册内置算子，业务进程启动时调用一次。
void RegisterBuiltinOperators();

// 抽取入口：加载配置后，对每个请求调用 Run。
class FeatureExtractor {
public:
    explicit FeatureExtractor(std::vector<FeatureConfig> configs);
    ExtractResponse Run(const FeatureValue& root, const RunOptions& options = {}) const;
    // 将一个请求按 item_list_path 展开成多条样本。
    // 每条样本 root 形如 {request: 原请求, item: 当前广告}，配置中用 request.xxx / item.xxx 引用。
    SampleResponse RunSamples(const FeatureValue& request_root,
                              const std::string& item_list_path,
                              const RunOptions& options = {}) const;
    BatchResponse RunBatch(const std::vector<FeatureValue>& request_roots,
                           const std::string& item_list_path,
                           const RunOptions& options = {}) const;
    std::unordered_map<std::string, OperatorMetrics> GetOperatorMetricsSnapshot() const;

    struct OperatorMetricsState {
        std::string operator_type;
        uint64_t call_count = 0;
        uint64_t error_count = 0;
        uint64_t default_count = 0;
        uint64_t total_latency_us = 0;
        std::vector<uint64_t> latency_samples_us;
    };

private:
    std::vector<FeatureConfig> configs_;
    std::vector<FeatureConfig> request_configs_;
    std::vector<FeatureConfig> item_configs_;
    std::unordered_map<std::string, std::shared_ptr<FeatureOperator>> operators_;
    mutable std::unordered_map<std::string, std::shared_ptr<FeatureContext>> request_cache_;
    mutable std::mutex request_cache_mu_;
    mutable std::unordered_map<std::string, OperatorMetricsState> operator_metrics_;
    mutable std::mutex operator_metrics_mu_;
};

}  // namespace fe_lite
