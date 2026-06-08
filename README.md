# FE Lite

语言：[English](README.en.md) | 中文

FE Lite 是一个面向在线广告预估和离线样本生产的轻量级 C++ 特征抽取框架。

它的核心目标是：用一份 XML 配置描述特征依赖和算子执行逻辑，把一条 `FeRequest` 请求展开成多条 `{user, item, label}` 样本，并支持后续将抽取算子打包成动态库供线上系统复用。

## 核心能力

- C++17 核心运行时，接口保持轻量。
- 使用 tinyxml2 解析 XML 特征配置。
- 支持 proto3 请求结构和 protobuf 反射适配。
- 基于 DAG 做依赖解析，不依赖纯线性顺序执行。
- 自动推断 `request / item / cross` scope，也支持 XML 显式覆盖。
- 同一请求内 request scope 特征只抽取一次，可复用到所有候选广告样本。
- item/cross 特征按候选广告逐条抽取。
- 支持多请求 Batch API。
- 支持可选 request cache。
- 支持可选 item 级并行执行。
- 支持可选算子指标：调用次数、平均耗时、P99 耗时、错误次数、默认值次数。
- 内置算子：`identity`、`hash`、`seq_truncate`、`seq_stats`、`time_gap`、`cross`、`exists`、`cast`。
- 支持通过 `.so` / `.dylib` 动态加载扩展算子。
- 提供基于 protobuf 的离线端到端 runner。

## 项目结构

```text
.
├── CMakeLists.txt                  # 构建规则和 thirdparty package 配置
├── fe_feature_extraction_prd.md     # 产品和设计文档
├── include/
│   ├── fe_lite.h                   # 核心公开 API
│   └── fe_lite_protobuf.h          # Protobuf 适配 API
├── src/
│   ├── fe_lite.cpp                 # 配置、DAG、scope、执行、cache、metrics
│   ├── operators.cpp               # 内置算子
│   └── protobuf_adapter.cpp        # Protobuf 反射转 FeatureValue
├── proto/
│   └── fe_lite.proto               # Demo 请求 schema
├── generated/                      # 生成的 proto3 C++ 代码
├── examples/
│   ├── proto_demo.cpp              # 进程内端到端 demo
│   └── offline_runner.cpp          # config + binary protobuf CLI runner
└── thirdparty/                     # 本地安装的头文件、库和工具
```

## 快速开始

### 构建

```bash
cmake -S . -B build -DCMAKE_OSX_SYSROOT=/Library/Developer/CommandLineTools/SDKs/MacOSX26.2.sdk
cmake --build build
```

项目优先使用 `thirdparty/*/install` 下的本地依赖，包括 protobuf、Abseil 和 tinyxml2。proto3 C++ 代码使用项目内置 `protoc` 生成，避免误用系统旧版 `protoc`。

### 运行 Demo

```bash
./build/fe_lite_proto_demo
```

Demo 会构造 `FeRequest` protobuf，将其转换为 `FeatureValue`，按候选广告展开样本，并打印抽取结果和算子指标。

### 运行测试

```bash
ctest --test-dir build --output-on-failure
```

当前 CTest 用例：

```text
fe_lite_proto_e2e
```

## 配置示例

```xml
<fe_config version="1.0">
    <feature name="user_app_hash"
             source="request.user_feature.app_id"
             type="hash"
             slot="1201"
             scope="request"/>

    <feature name="user_item_cross"
             source="u=user_app_hash,item=item.item_id"
             type="cross"
             slot="1301"/>

    <feature name="candidate_item_ids"
             source="items.item_id"
             type="identity"
             slot="1501"
             scope="request"/>

    <feature name="label_click"
             source="item.click"
             type="identity"
             slot="9001"
             scope="item"/>
</fe_config>
```

路径命名空间语义：

| 命名空间 | 含义 |
| --- | --- |
| `request.xxx` | 整个请求级 protobuf 字段，不包含当前广告语义。 |
| `item.xxx` | 当前候选广告，在 item 循环中逐条变化。 |
| `items.xxx` | 当前请求内全量候选广告列表。 |

scope 语义：

| Scope | 执行方式 |
| --- | --- |
| `request` | 每个请求执行一次，结果可复用到所有广告样本。 |
| `item` | 每个候选广告执行一次。 |
| `cross` | 每个候选广告执行一次，通常同时依赖 request 和 item 特征。 |

如果 XML 中没有配置 `scope`，FE Lite 会根据 source 路径和上游依赖自动推断。

## C++ 使用方式

```cpp
#include "fe_lite.h"
#include "fe_lite.pb.h"
#include "fe_lite_protobuf.h"

fe_lite::RegisterBuiltinOperators();

std::string xml = R"xml(
<fe_config version="1.0">
    <feature name="user_app_hash" source="request.user_feature.app_id" type="hash" slot="1201" scope="request"/>
    <feature name="user_item_cross" source="u=user_app_hash,item=item.item_id" type="cross" slot="1301"/>
</fe_config>
)xml";

fe_lite::FeatureExtractor extractor(fe_lite::LoadConfigXml(xml));

fe_lite::pb::FeRequest req;
// 填充 context、用户特征和候选广告。

fe_lite::RunOptions options;
options.enable_item_parallel = true;
options.enable_operator_metrics = true;

auto root = fe_lite::FromProtoMessage(req);
auto samples = extractor.RunSamples(root, "user_action.user_action_item_info", options);
```

## 离线 Runner

offline runner 接收 XML 配置、二进制序列化后的 `FeRequest`，以及 repeated item 路径：

```bash
./build/fe_lite_offline_runner <config.xml> <request.pb> user_action.user_action_item_info
```

它用于使用真实 protobuf 样本做端到端校验：配置解析、protobuf 反射、DAG 执行、scope 复用、item 展开和特征输出。

## RunOptions

```cpp
struct RunOptions {
    bool enable_request_cache = false;
    bool enable_operator_metrics = false;
    bool enable_item_parallel = true;
    size_t item_parallel_threshold = 64;
    size_t max_item_workers = 0;
    std::string request_cache_key;
};
```

说明：

- request cache 默认关闭，开启时需要显式传入 `request_cache_key`。
- 如果 request scope 特征依赖 `items.xxx`，cache key 必须包含候选列表或请求唯一信息。
- item 并行默认开启，但只有 item 数量达到 `item_parallel_threshold` 后才会启用。
- 算子指标默认关闭，避免在线链路产生不必要开销。

## 算子

内置算子：

| 算子 | 说明 |
| --- | --- |
| `identity` | 透传标量、列表、结构体或对象列表。 |
| `hash` | 对 int/string 以及 int/string list 执行 MurmurHash64A。 |
| `seq_truncate` | 截断序列或对象列表输入。 |
| `seq_stats` | 生成 count、sum、avg 等多输出统计结果。 |
| `time_gap` | 计算时间间隔特征。 |
| `cross` | 将命名输入拼接后 hash 成交叉特征。 |
| `exists` | 判断输入是否存在。 |
| `cast` | 转换特征值类型。 |

自定义算子实现 `FeatureOperator`：

```cpp
class MyOperator final : public fe_lite::FeatureOperator {
public:
    fe_lite::Status Init(const fe_lite::FeatureConfig& cfg) override;

    fe_lite::Status Execute(const fe_lite::FeatureConfig& cfg,
                            fe_lite::FeatureContext& ctx,
                            const std::vector<fe_lite::FeatureValue>& inputs,
                            std::vector<fe_lite::FeatureOutput>& outputs) const override;
};
```

动态库注册入口：

```cpp
extern "C" void RegisterFeLiteOperators(fe_lite::OperatorRegistry* registry);
```

加载动态库：

```cpp
fe_lite::OperatorRegistry::Instance().LoadPlugin("my_feature_ops.so");
```

## 设计说明

- `FeatureExtractor` 构造阶段完成 DAG 构建、依赖校验、scope 推断和算子初始化。
- 运行时会拆分 request scope 和 item/cross scope，避免用户侧特征在同一请求内重复抽取。
- 中间结果可以通过 feature name 引用，例如 `user_app_hash`。
- 多输出算子会写入结构化中间结果，例如 `seq_stats.sum` 和 `seq_stats.avg`。
- 对于空 repeated protobuf 字段，在 schema 信息可用时会保留为有类型的空列表。
- 错误处理通过 feature 级配置控制，例如 `on_error`、`default` 和多输出默认值。

## 当前边界

- protobuf 当前会一次性转换成 `FeatureValue`，lazy protobuf resolver 暂未实现。
- item 并行目前使用临时 worker 线程，尚未接入长期驻留的生产级线程池。
- offline runner 当前执行真实样本端到端抽取，暂不提供单独 validate-only 模式。
- request cache 当前较轻量，尚未实现 TTL、LRU 淘汰或分布式 cache 集成。

## 详细文档

更多设计细节见 [fe_feature_extraction_prd.md](fe_feature_extraction_prd.md)。

## License

暂未选择 License。
