# FE Lite

FE Lite 是一个面向在线广告预估和离线样本生产的轻量级 C++ 特征抽取框架。

FE Lite is a lightweight C++ feature extraction framework for online ad ranking and offline sample generation.

它的核心目标是：用一份 XML 配置描述特征依赖和算子执行逻辑，把一条 `FeRequest` 请求展开成多条 `{user, item, label}` 样本，并支持后续将抽取算子打包成动态库供线上系统复用。

Its goal is to describe feature dependencies and operators with XML, expand one `FeRequest` into multiple `{user, item, label}` samples, and allow custom operators to be packaged as shared libraries for production serving.

## Features

- C++17 core runtime with compact APIs.
- XML feature config parsing through tinyxml2.
- Proto3 request schema and protobuf reflection adapter.
- DAG-based dependency resolution instead of pure linear execution.
- Automatic `request / item / cross` scope inference, with optional XML override.
- Request-scope feature reuse across all candidate items in the same request.
- Per-item extraction for item and cross features.
- Batch API for multiple requests.
- Optional request cache.
- Optional item-level parallel execution.
- Optional operator metrics: call count, average latency, P99 latency, errors, defaults.
- Built-in operators: `identity`, `hash`, `seq_truncate`, `seq_stats`, `time_gap`, `cross`, `exists`, `cast`.
- Dynamic operator plugin loading through `.so` / `.dylib`.
- Offline runner for protobuf-based end-to-end extraction checks.

## Project Layout

```text
.
├── CMakeLists.txt                  # Build rules and thirdparty package wiring
├── fe_feature_extraction_prd.md     # Product/design document
├── include/
│   ├── fe_lite.h                   # Core public API
│   └── fe_lite_protobuf.h          # Protobuf adapter API
├── src/
│   ├── fe_lite.cpp                 # Config, DAG, scope, execution, cache, metrics
│   ├── operators.cpp               # Built-in operators
│   └── protobuf_adapter.cpp        # Protobuf reflection to FeatureValue
├── proto/
│   └── fe_lite.proto               # Demo request schema
├── generated/                      # Generated proto3 C++ sources
├── examples/
│   ├── proto_demo.cpp              # End-to-end in-process demo
│   └── offline_runner.cpp          # CLI runner for config + binary protobuf
└── thirdparty/                     # Local installed headers/libs/tools
```

## Quick Start

### Build

```bash
cmake -S . -B build -DCMAKE_OSX_SYSROOT=/Library/Developer/CommandLineTools/SDKs/MacOSX26.2.sdk
cmake --build build
```

The project uses local thirdparty packages under `thirdparty/*/install`, including protobuf, Abseil, and tinyxml2. The bundled `protoc` is used to generate proto3 C++ code, avoiding old system `protoc` versions.

### Run Demo

```bash
./build/fe_lite_proto_demo
```

The demo builds a `FeRequest` protobuf, converts it to `FeatureValue`, expands candidate ads into samples, and prints extracted features and operator metrics.

### Run Tests

```bash
ctest --test-dir build --output-on-failure
```

Current CTest target:

```text
fe_lite_proto_e2e
```

## Configuration Example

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

Path namespace semantics:

| Namespace | Meaning |
| --- | --- |
| `request.xxx` | Full request-level protobuf fields. No current-item semantics. |
| `item.xxx` | Current candidate ad/item in the per-item loop. |
| `items.xxx` | Full candidate ad/item list in the request. |

Scope semantics:

| Scope | Execution |
| --- | --- |
| `request` | Runs once per request and can be reused by all item samples. |
| `item` | Runs once for each candidate item. |
| `cross` | Runs once for each candidate item and usually depends on both request and item features. |

If `scope` is omitted, FE Lite infers it from source paths and upstream feature dependencies.

## C++ Usage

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
// Fill req with context, user features, and candidate items.

fe_lite::RunOptions options;
options.enable_item_parallel = true;
options.enable_operator_metrics = true;

auto root = fe_lite::FromProtoMessage(req);
auto samples = extractor.RunSamples(root, "user_action.user_action_item_info", options);
```

## Offline Runner

The offline runner accepts an XML config, a binary serialized `FeRequest`, and the repeated item path:

```bash
./build/fe_lite_offline_runner <config.xml> <request.pb> user_action.user_action_item_info
```

It is intended for end-to-end validation with real protobuf samples: config parsing, protobuf reflection, DAG execution, scope reuse, item expansion, and feature output.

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

Notes:

- Request cache is off by default and requires an explicit `request_cache_key`.
- If a `request` scope feature uses `items.xxx`, the cache key must include candidate-list identity.
- Item parallelism is enabled by default, but only starts when item count reaches `item_parallel_threshold`.
- Operator metrics are off by default to avoid unnecessary online overhead.

## Operators

Built-in operators:

| Operator | Description |
| --- | --- |
| `identity` | Pass through scalar, list, struct, or object-list values. |
| `hash` | MurmurHash64A for int/string and int/string lists. |
| `seq_truncate` | Truncate sequence/object-list input. |
| `seq_stats` | Produce multiple outputs such as count, sum, and avg. |
| `time_gap` | Compute time gap features. |
| `cross` | Hash a structured set of named inputs into a cross feature. |
| `exists` | Emit whether an input exists. |
| `cast` | Cast feature value type. |

Custom operators implement `FeatureOperator`:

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

Dynamic plugin entry:

```cpp
extern "C" void RegisterFeLiteOperators(fe_lite::OperatorRegistry* registry);
```

Load plugin:

```cpp
fe_lite::OperatorRegistry::Instance().LoadPlugin("my_feature_ops.so");
```

## Design Notes

- DAG construction, dependency validation, scope inference, and operator initialization happen when `FeatureExtractor` is constructed.
- Runtime execution separates request-scope features from item/cross features.
- Intermediate feature outputs are addressable by feature name, for example `user_app_hash`.
- Multi-output operators write a struct-like intermediate value, for example `seq_stats.sum` and `seq_stats.avg`.
- Empty repeated protobuf fields are preserved as typed empty lists when schema information is available.
- Error behavior is controlled through feature-level config such as `on_error`, `default`, and multi-output defaults.

## Current Limits

- Protobuf values are currently converted eagerly into `FeatureValue`; lazy protobuf resolving is intentionally deferred.
- Item parallelism currently uses temporary worker threads instead of a long-lived production thread pool.
- Offline runner executes real samples end-to-end, but does not yet provide a separate static validate-only mode.
- Request cache is simple and does not yet include TTL, LRU eviction, or distributed cache integration.

## Documentation

See [fe_feature_extraction_prd.md](fe_feature_extraction_prd.md) for the detailed PRD, config rules, execution model, error handling, and roadmap.

## License

No license has been selected yet.
