#include "fe_lite.h"
#include "fe_lite.pb.h"
#include "fe_lite_protobuf.h"

#include <iostream>

int main() {
    fe_lite::RegisterBuiltinOperators();

    fe_lite::pb::FeRequest req;
    req.set_version("v1");
    req.mutable_context()->set_req_id("r001");
    req.mutable_context()->set_event_time(1700000000);
    req.mutable_context()->set_traffic_type(1);
    req.mutable_user_feature()->add_app_id(11);
    req.mutable_user_feature()->add_app_id(22);
    req.mutable_user_feature()->add_app_id(33);
    req.mutable_user_feature()->add_event_time(100);
    req.mutable_user_feature()->add_event_time(200);
    req.mutable_user_feature()->add_event_time(350);

    auto* a1 = req.mutable_user_action()->add_user_action_item_info();
    a1->set_item_id(9001);
    a1->set_ad_group_id(8001);
    a1->set_creative_id(6001);
    a1->set_click(1);
    auto* a2 = req.mutable_user_action()->add_user_action_item_info();
    a2->set_item_id(9002);
    a2->set_ad_group_id(8002);
    a2->set_creative_id(6002);
    a2->set_click(0);

    const std::string xml = R"xml(
<fe_config version="1.0">
    <feature name="user_app_hash" source="request.user_feature.app_id" type="hash" slot="1201" scope="request"/>
    <feature name="user_item_cross" source="u=user_app_hash,item=item.item_id" type="cross" slot="1301"/>
    <feature name="candidate_item_ids" source="items.item_id" type="identity" slot="1501" scope="request"/>
    <feature name="empty_behavior_click_ids" source="request.user_feature.behavior_detail.click_id" type="identity" slot="1601" scope="request"/>
    <feature name="label_click" source="item.click" type="identity" slot="9001" scope="item"/>
</fe_config>
)xml";

    fe_lite::FeatureExtractor extractor(fe_lite::LoadConfigXml(xml));
    auto root = fe_lite::FromProtoMessage(req);
    fe_lite::RunOptions options;
    options.enable_request_cache = true;
    options.enable_operator_metrics = true;
    options.request_cache_key = req.context().req_id();
    auto samples = extractor.RunSamples(root, "user_action.user_action_item_info", options);
    auto batch = extractor.RunBatch({root}, "user_action.user_action_item_info", options);
    (void)batch;
    for (const auto& sample : samples.samples) {
        std::cout << "sample item_index=" << sample.item_index << " item_id=" << sample.item_id << "\n";
        for (const auto& f : sample.response.features) {
            std::cout << "  " << f.slot << " " << f.name << " = " << f.value.DebugString() << "\n";
        }
    }
    std::cout << "operator metrics\n";
    for (const auto& kv : extractor.GetOperatorMetricsSnapshot()) {
        const auto& m = kv.second;
        std::cout << "  " << kv.first
                  << " type=" << m.operator_type
                  << " calls=" << m.call_count
                  << " avg_us=" << m.avg_latency_us
                  << " p99_us=" << m.p99_latency_us
                  << " errors=" << m.error_count
                  << " defaults=" << m.default_count
                  << "\n";
    }
    return 0;
}
