#pragma once

#include "fe_lite.h"

namespace google {
namespace protobuf {
class Message;
}  // namespace protobuf
}  // namespace google

namespace fe_lite {

// 将任意 proto3/proto2 Message 通过 Reflection 转成 FeatureValue::Struct。
// 该适配器不依赖具体业务 proto 生成类，只依赖 google::protobuf::Message。
FeatureValue FromProtoMessage(const google::protobuf::Message& message);

}  // namespace fe_lite
