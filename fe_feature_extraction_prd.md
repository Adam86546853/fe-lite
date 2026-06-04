# FE Lite C++ 特征抽取框架 PRD

## 1. 文档信息

| 项目 | 内容 |
| --- | --- |
| 产品名称 | FE Lite C++ 特征抽取框架 |
| 文档类型 | PRD / 当前实现说明 |
| 当前版本 | v0.3 |
| 目标读者 | 广告/推荐/搜索算法工程师、后端研发、测试工程师 |
| 适用场景 | 在线预估特征抽取、离线样本回放、端到端配置验证 |

## 2. 背景与目标

广告打分链路通常是一条请求包含用户侧/context 特征和 N 个待打分广告。用户侧特征在同一请求内相同，广告侧和交叉特征随 item 变化。FE Lite 的目标是用 C++ 实现一套配置驱动、可复用、可扩展的特征抽取框架，支持在线预估系统以动态库方式集成，也支持离线 runner 使用样例 PB 做端到端校验。

当前实现重点：

1. XML 配置驱动 feature 抽取。
2. 基于 protobuf reflection 将 FeRequest 转为统一 `FeatureValue`。
3. 使用 DAG 依赖推断和拓扑执行，不依赖 XML 线性顺序。
4. 自动推断 `request/item/cross` scope，并支持配置覆盖。
5. 每个请求只执行一次 request scope，广告循环只执行 item/cross scope。
6. 支持 `request`、`item`、`items` 三个虚拟命名空间。
7. 支持 repeated message 空列表下游字段自然输出 typed empty list。
8. 支持算子 `Init`、实例复用、动态 so/dylib 加载入口。
9. 支持 batch API、显式 request cache、offline runner 和算子 metrics。

非目标：

1. 暂不建设配置平台、审批流、灰度系统和热加载。
2. 暂不实现 lazy protobuf resolver；当前仍使用 `FromProtoMessage` 一次性转换。
3. 暂不实现复杂线程池，当前 item 并行通过 `RunOptions` 控制。
4. 暂不实现完整静态类型系统，主要依赖配置构建和样例 PB 端到端校验。

## 3. 当前目录与构建

核心目录：

```text
include/fe_lite.h              核心接口、FeatureValue、RunOptions、OperatorRegistry
include/fe_lite_protobuf.h     protobuf adapter 入口
src/fe_lite.cpp                配置解析、DAG/scope、执行引擎、cache、metrics
src/operators.cpp              内置算子
src/protobuf_adapter.cpp       protobuf reflection -> FeatureValue
proto/fe_lite.proto            FeRequest/UserAction 示例协议
examples/proto_demo.cpp        端到端 demo
examples/offline_runner.cpp    离线单 PB runner
generated/fe_lite.pb.*         项目内 protoc 生成代码
thirdparty/*/install           protobuf、abseil、tinyxml2 安装产物
```

构建与运行：

```bash
cmake -S . -B build -DCMAKE_OSX_SYSROOT=/Library/Developer/CommandLineTools/SDKs/MacOSX26.2.sdk
cmake --build build
./build/fe_lite_proto_demo
ctest --test-dir build --output-on-failure
```

offline runner：

```bash
./build/fe_lite_offline_runner <config.xml> <request.pb> <item_list_path>
```

## 4. 核心数据模型

### 4.1 FeatureValue

`FeatureValue` 统一封装算子输入和输出：

```cpp
Null
Int64 / Double / String / Bool
Int64List / DoubleList / StringList / BoolList
Struct
ObjectList
```

`Struct` 用于结构化中间结果：

```text
seq_all = {
  appid: [11,22,33],
  event_time: [100,200,350]
}
```

`ObjectList` 用于 repeated message。当前实现保存：

```text
rows         repeated message 每一行
field_types 该 repeated message 的子字段类型
```

因此当用户行为列表为空时：

```text
request.user_feature.behavior_detail = []
```

继续取字段：

```text
request.user_feature.behavior_detail.click_id
```

会根据 protobuf descriptor 返回：

```text
Int64List([])
```

而不是 `Null`。

### 4.2 FeatureConfig

单条 XML feature 对应 `FeatureConfig`：

```text
name             feature 别名和 intermediate key
source           输入来源
type             算子名称
slot             单输出最终槽位
slots            多输出字段到槽位映射
params           算子参数
default_value    错误默认值
on_error         fail / skip / default / empty
scope            request / item / cross，可选
enable           是否启用
```

### 4.3 RunOptions

运行选项：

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

1. `enable_request_cache` 默认关闭；开启时按 `request_cache_key` 复用 request scope 结果。
2. `enable_operator_metrics` 默认关闭；线上可按需打开。
3. `enable_item_parallel` 默认开启；广告数达到阈值后并行执行 item/cross scope。
4. `max_item_workers=0` 表示使用硬件并发数，无法获取时默认 4。

## 5. 配置格式

示例：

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

    <feature name="empty_behavior_click_ids"
             source="request.user_feature.behavior_detail.click_id"
             type="identity"
             slot="1601"
             scope="request"/>

    <feature name="label_click"
             source="item.click"
             type="identity"
             slot="9001"
             scope="item"/>
</fe_config>
```

字段说明：

| 字段 | 必填 | 说明 |
| --- | --- | --- |
| name | 是 | feature 唯一别名，不能包含 `.`，不能为 `request/item/items` |
| source | 是 | 输入来源，支持 `alias=path` 多输入 |
| type | 是 | 算子名称 |
| slot | 否 | 单输出最终槽位 |
| slots | 否 | 多输出槽位映射，例如 `count=1401,avg=1402` |
| params | 否 | 算子参数，例如 `limit=300,mode=tail` |
| scope | 否 | request/item/cross，未配置则自动推断 |
| on_error | 否 | fail/skip/default/empty，默认 fail |
| default_value | 否 | on_error=default 时使用 |
| enable | 否 | false 时跳过该 feature |

## 6. source 命名空间

当前支持三个虚拟命名空间：

```text
request.xxx  整个 FeRequest
item.xxx     当前广告，等效于 item_list_path[i].xxx
items.xxx    全量广告列表，等效于 item_list_path.xxx
```

当：

```text
item_list_path = user_action.user_action_item_info
```

则：

```text
item.item_id
= request.user_action.user_action_item_info[i].item_id

items.item_id
= request.user_action.user_action_item_info.item_id
= [9001,9002,...]
```

配置中推荐：

1. 当前广告字段使用 `item.xxx`。
2. 全量候选广告列表使用 `items.xxx`。
3. 用户侧/context 字段使用 `request.xxx`。
4. 避免用 `request.user_action.user_action_item_info.xxx` 表示当前广告，防止歧义。

## 7. DAG 与 scope 执行

框架在 `FeatureExtractor` 构造阶段完成：

1. 配置校验。
2. source 依赖分析。
3. DAG 拓扑排序。
4. scope 自动推断。
5. scope 配置覆盖校验。
6. 算子实例创建和 `Init`。

scope 推断规则：

```text
request.xxx -> request
items.xxx   -> request
item.xxx    -> item
request + item -> cross
依赖中间结果时继承并合并上游 scope
```

覆盖规则：

```text
request 可覆盖为 request/item/cross
item 可覆盖为 item/cross
cross 只能是 cross
```

执行流程：

```text
RunSamples(request):
  1. 从 request 解析 item_list_path
  2. 构造 request scope root: {request, items}
  3. 执行 request_configs_，每个请求一次
  4. 对每个广告构造 item root: {request, item, items}
  5. item/cross 阶段复用 request_ctx 作为 parent
  6. 输出 = request outputs + 当前广告 outputs
```

## 8. 中间结果与输出

`SaveOutputs` 同时写两个位置：

1. `intermediate[cfg.name]`：供下游 feature 引用。
2. `outputs`：当配置了 `slot/slots` 时写入最终响应。

单输出：

```xml
<feature name="user_app_hash" source="request.user_feature.app_id" type="hash" slot="1201"/>
```

算子输出：

```text
outs = {"value": [...]}
```

保存为：

```text
intermediate["user_app_hash"] = [...]
outputs += slot 1201
```

多输出：

```xml
<feature name="seq_appid_stats"
         source="request.user_feature.app_id"
         type="sequence_stats"
         slots="count=1401,sum=1402,avg=1403"/>
```

保存为：

```text
intermediate["seq_appid_stats"] = {
  count: ...,
  sum: ...,
  avg: ...
}
outputs += seq_appid_stats.count / sum / avg
```

## 9. 错误处理

错误来源：

1. source 解析失败。
2. source 解析异常。
3. 算子不存在。
4. 算子 `Execute` 返回错误。
5. 算子 `Execute` 抛异常。
6. 配置非法。

策略：

| on_error | 行为 |
| --- | --- |
| fail | 抛错并终止当前请求 |
| skip | 当前 feature skipped，下游依赖整体 skipped |
| empty | 输出 Null |
| default | 输出 default_value |

默认值解析：

```text
"0"       -> Int64
"0.0"     -> Double
"true"    -> Bool
"false"   -> Bool
"[]"      -> 空 Int64List
"unknown" -> String
```

多输出 default 必须逐字段配置：

```xml
default_value="count=0,sum=0.0,avg=0.0"
```

## 10. 内置算子

| 算子 | 输入 | 输出 | 说明 |
| --- | --- | --- | --- |
| identity | 任意 | 原值 | 单输入透传，多输入由 SourceResolver 先组装 Struct |
| hash | int/string/int list/string list | int64/int64 list | MurmurHash64A |
| seq_truncate | ObjectList/int64 list | 同类型 | 支持 `limit`、`mode=head/tail`，ObjectList 保留 schema |
| sequence_stats | int64 list/double list | count/sum/avg | 多输出 |
| time_gap | int64 list | int64 list | 相邻时间差 |
| cross | Struct | int64 | 字段拼接后 MurmurHash |
| exists | 任意 | bool | 是否非 Null |
| cast | 任意 | 原值 | 当前占位透传 |

## 11. 算子扩展与动态库

算子接口：

```cpp
class FeatureOperator {
public:
    virtual Status Init(const FeatureConfig& cfg);
    virtual Status Execute(const FeatureConfig& cfg,
                           FeatureContext& ctx,
                           const std::vector<FeatureValue>& inputs,
                           std::vector<FeatureOutput>& outputs) const = 0;
};
```

`FeatureExtractor` 构造时为每个 feature 创建并 `Init` 算子实例，运行时复用实例。

动态库加载：

```cpp
OperatorRegistry::Instance().LoadPlugin("xxx.so");
```

插件需要导出：

```cpp
extern "C" void RegisterFeLiteOperators(fe_lite::OperatorRegistry*);
```

## 12. Batch、Cache 与离线

Batch API：

```cpp
BatchResponse RunBatch(const std::vector<FeatureValue>& request_roots,
                       const std::string& item_list_path,
                       const RunOptions& options = {}) const;
```

request cache：

```cpp
RunOptions options;
options.enable_request_cache = true;
options.request_cache_key = "request_or_user_key";
```

注意：如果 request scope 依赖 `items.xxx`，cache key 必须包含候选列表或请求唯一信息，避免跨请求误复用。

offline runner 通过真实样例 PB 走完整抽取流程，用于预上线校验：

```bash
./build/fe_lite_offline_runner config.xml request.pb user_action.user_action_item_info
```

## 13. 并发与性能

当前并发模型：

1. `FeatureExtractor` 初始化后只读，可被多请求共享。
2. 每个请求独立 `FeatureContext`。
3. request scope 每请求执行一次。
4. item/cross scope 可按广告并行。
5. `OperatorRegistry` Register/Create 加锁。
6. operator metrics 可按 `RunOptions` 开关采集。

item 并行配置：

```cpp
RunOptions options;
options.enable_item_parallel = true;
options.item_parallel_threshold = 64;
options.max_item_workers = 8;
```

说明：

1. 广告数低于阈值时单线程执行，避免线程开销。
2. 当前使用临时 worker，不引入复杂线程池。
3. 后续如在线高 QPS 且大广告请求较多，可接入进程级线程池。

## 14. Metrics

算子 metrics 通过开关控制，默认关闭：

```cpp
RunOptions options;
options.enable_operator_metrics = true;
```

快照接口：

```cpp
std::unordered_map<std::string, OperatorMetrics> GetOperatorMetricsSnapshot() const;
```

记录字段：

```text
operator_type
call_count
error_count
default_count
avg_latency_us
p99_latency_us
```

当前 metrics 按 feature name 统计。source 解析错误不计入算子耗时。

## 15. 配置校验

构造 `FeatureExtractor` 时完成：

1. feature name 非空、唯一。
2. feature name 不能包含 `.`。
3. feature name 不能为 `request/item/items`。
4. source 非空，路径片段合法。
5. type 非空，operator 必须已注册。
6. on_error 合法。
7. slot 全局唯一。
8. slot 与 slots 不能同时配置。
9. 多输出 default 覆盖校验。
10. DAG 无环，依赖可解析。
11. scope 覆盖合法。

更完整的 schema/type 静态校验暂不实现；当前建议使用 offline runner + 样例 PB 做端到端预检。

## 16. 当前限制

1. 仍使用 eager protobuf adapter：`FromProtoMessage(req)` 一次性转换 PB。
2. 暂不实现 lazy protobuf resolver。
3. 暂不实现配置热加载、灰度、回滚。
4. 暂不实现完整静态类型系统。
5. offline runner 当前读取单个二进制 FeRequest PB。
6. item 并行使用临时 worker，不是进程级线程池。
7. `default_value="[]"` 当前解析为空 Int64List，暂不区分 string/double/bool 空列表。

## 17. 验收标准

1. 给定 XML 和 FeRequest PB，demo 能输出每个广告样本特征。
2. request scope 只执行一次，item/cross scope 按广告执行。
3. `request/item/items` 命名空间解析正确。
4. 空 repeated message 子字段输出 typed empty list。
5. slot/name/source/on_error/scope 基础校验生效。
6. 算子 `Init` 在初始化阶段执行，运行时复用实例。
7. on_error 能处理 source 错误、算子错误和算子异常。
8. Batch API 和 offline runner 可构建运行。
9. 动态库加载接口可用于注册外部算子。
10. CTest 端到端测试通过。

## 18. 后续可选方向

1. 大广告数并行压测。
2. 离线多文件 batch runner。
3. LRU/TTL user cache。
4. 更完整的配置 schema/type 校验。
5. lazy protobuf resolver。
6. 进程级线程池。
7. 配置版本治理和热加载。
