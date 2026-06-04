#include "fe_lite_protobuf.h"

#include <google/protobuf/descriptor.h>
#include <google/protobuf/message.h>

namespace fe_lite {
namespace {

FeatureValue::Type FeatureTypeFromField(const google::protobuf::FieldDescriptor* field) {
    if (field->is_repeated()) {
        switch (field->cpp_type()) {
            case google::protobuf::FieldDescriptor::CPPTYPE_INT32:
            case google::protobuf::FieldDescriptor::CPPTYPE_INT64:
            case google::protobuf::FieldDescriptor::CPPTYPE_UINT32:
            case google::protobuf::FieldDescriptor::CPPTYPE_UINT64:
                return FeatureValue::Type::Int64List;
            case google::protobuf::FieldDescriptor::CPPTYPE_DOUBLE:
            case google::protobuf::FieldDescriptor::CPPTYPE_FLOAT:
                return FeatureValue::Type::DoubleList;
            case google::protobuf::FieldDescriptor::CPPTYPE_STRING:
                return FeatureValue::Type::StringList;
            case google::protobuf::FieldDescriptor::CPPTYPE_BOOL:
                return FeatureValue::Type::BoolList;
            case google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE:
                return FeatureValue::Type::ObjectList;
            default:
                return FeatureValue::Type::Null;
        }
    }
    switch (field->cpp_type()) {
        case google::protobuf::FieldDescriptor::CPPTYPE_INT32:
        case google::protobuf::FieldDescriptor::CPPTYPE_INT64:
        case google::protobuf::FieldDescriptor::CPPTYPE_UINT32:
        case google::protobuf::FieldDescriptor::CPPTYPE_UINT64:
            return FeatureValue::Type::Int64;
        case google::protobuf::FieldDescriptor::CPPTYPE_DOUBLE:
        case google::protobuf::FieldDescriptor::CPPTYPE_FLOAT:
            return FeatureValue::Type::Double;
        case google::protobuf::FieldDescriptor::CPPTYPE_STRING:
            return FeatureValue::Type::String;
        case google::protobuf::FieldDescriptor::CPPTYPE_BOOL:
            return FeatureValue::Type::Bool;
        case google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE:
            return FeatureValue::Type::Struct;
        default:
            return FeatureValue::Type::Null;
    }
}

std::map<std::string, FeatureValue::Type> MessageFieldTypes(const google::protobuf::Descriptor* descriptor) {
    std::map<std::string, FeatureValue::Type> fields;
    for (int i = 0; i < descriptor->field_count(); ++i) {
        const auto* field = descriptor->field(i);
        fields[std::string(field->name())] = FeatureTypeFromField(field);
    }
    return fields;
}

FeatureValue FromRepeatedField(const google::protobuf::Message& message,
                               const google::protobuf::FieldDescriptor* field,
                               const google::protobuf::Reflection* reflection) {
    const int n = reflection->FieldSize(message, field);
    switch (field->cpp_type()) {
        case google::protobuf::FieldDescriptor::CPPTYPE_INT32:
        case google::protobuf::FieldDescriptor::CPPTYPE_INT64: {
            std::vector<int64_t> values;
            values.reserve(n);
            for (int i = 0; i < n; ++i) values.push_back(reflection->GetRepeatedInt64(message, field, i));
            return FeatureValue::IntList(std::move(values));
        }
        case google::protobuf::FieldDescriptor::CPPTYPE_UINT32:
        case google::protobuf::FieldDescriptor::CPPTYPE_UINT64: {
            std::vector<int64_t> values;
            values.reserve(n);
            for (int i = 0; i < n; ++i) values.push_back(static_cast<int64_t>(reflection->GetRepeatedUInt64(message, field, i)));
            return FeatureValue::IntList(std::move(values));
        }
        case google::protobuf::FieldDescriptor::CPPTYPE_DOUBLE:
        case google::protobuf::FieldDescriptor::CPPTYPE_FLOAT: {
            std::vector<double> values;
            values.reserve(n);
            for (int i = 0; i < n; ++i) values.push_back(reflection->GetRepeatedDouble(message, field, i));
            return FeatureValue::DoubleList(std::move(values));
        }
        case google::protobuf::FieldDescriptor::CPPTYPE_STRING: {
            std::vector<std::string> values;
            values.reserve(n);
            for (int i = 0; i < n; ++i) values.push_back(reflection->GetRepeatedString(message, field, i));
            return FeatureValue::StringList(std::move(values));
        }
        case google::protobuf::FieldDescriptor::CPPTYPE_BOOL: {
            std::vector<bool> values;
            values.reserve(n);
            for (int i = 0; i < n; ++i) values.push_back(reflection->GetRepeatedBool(message, field, i));
            return FeatureValue::BoolList(std::move(values));
        }
        case google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE: {
            FeatureValue::ObjectList rows;
            rows.reserve(n);
            for (int i = 0; i < n; ++i) {
                FeatureValue row = FromProtoMessage(reflection->GetRepeatedMessage(message, field, i));
                rows.push_back(std::get<std::shared_ptr<FeatureValue::Struct>>(row.data));
            }
            return FeatureValue::ObjectListValue(std::move(rows), MessageFieldTypes(field->message_type()));
        }
        default:
            return FeatureValue::Null();
    }
}

FeatureValue FromSingularField(const google::protobuf::Message& message,
                               const google::protobuf::FieldDescriptor* field,
                               const google::protobuf::Reflection* reflection) {
    switch (field->cpp_type()) {
        case google::protobuf::FieldDescriptor::CPPTYPE_INT32:
            return FeatureValue::Int(reflection->GetInt32(message, field));
        case google::protobuf::FieldDescriptor::CPPTYPE_INT64:
            return FeatureValue::Int(reflection->GetInt64(message, field));
        case google::protobuf::FieldDescriptor::CPPTYPE_UINT32:
            return FeatureValue::Int(static_cast<int64_t>(reflection->GetUInt32(message, field)));
        case google::protobuf::FieldDescriptor::CPPTYPE_UINT64:
            return FeatureValue::Int(static_cast<int64_t>(reflection->GetUInt64(message, field)));
        case google::protobuf::FieldDescriptor::CPPTYPE_DOUBLE:
            return FeatureValue::Double(reflection->GetDouble(message, field));
        case google::protobuf::FieldDescriptor::CPPTYPE_FLOAT:
            return FeatureValue::Double(reflection->GetFloat(message, field));
        case google::protobuf::FieldDescriptor::CPPTYPE_STRING:
            return FeatureValue::String(reflection->GetString(message, field));
        case google::protobuf::FieldDescriptor::CPPTYPE_BOOL:
            return FeatureValue::Bool(reflection->GetBool(message, field));
        case google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE:
            return FromProtoMessage(reflection->GetMessage(message, field));
        default:
            return FeatureValue::Null();
    }
}

}  // namespace

FeatureValue FromProtoMessage(const google::protobuf::Message& message) {
    FeatureValue::Struct fields;
    const auto* descriptor = message.GetDescriptor();
    const auto* reflection = message.GetReflection();
    for (int i = 0; i < descriptor->field_count(); ++i) {
        const auto* field = descriptor->field(i);
        FeatureValue value;
        if (field->is_repeated()) {
            value = FromRepeatedField(message, field, reflection);
        } else {
            // proto3 标量默认值也会被读取出来；message 字段未设置时保持 Null，减少误判。
            if (field->cpp_type() == google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE &&
                !reflection->HasField(message, field)) {
                value = FeatureValue::Null();
            } else {
                value = FromSingularField(message, field, reflection);
            }
        }
        // protobuf 34 的 field name 是 string_view，这里落成 std::string 作为框架字段名。
        fields[std::string(field->name())] = std::make_shared<FeatureValue>(std::move(value));
    }
    return FeatureValue::StructValue(std::move(fields));
}

}  // namespace fe_lite
