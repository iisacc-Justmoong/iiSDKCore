#include "FeatureRequestC.h"
#include "FeatureRequest.h"

namespace {
using namespace ii::runtime;
using ii::core::ErrorCode;

// Keep numeric state values stable for clients that cannot import C++ types.
static_assert(int(DependencyState::available)==IISDKCORE_FEATURE_AVAILABLE &&
              int(DependencyState::missing)==IISDKCORE_FEATURE_MISSING &&
              int(DependencyState::incompatible)==IISDKCORE_FEATURE_INCOMPATIBLE &&
              int(DependencyState::blocked)==IISDKCORE_FEATURE_BLOCKED);
const char* status_name(FeatureStatus status) {
    switch (status) {
    case FeatureStatus::ready: return "ready";
    case FeatureStatus::needs_build: return "needs_build";
    case FeatureStatus::blocked: return "blocked";
    case FeatureStatus::probe_failed: return "probe_failed";
    case FeatureStatus::build_failed: return "build_failed";
    case FeatureStatus::verification_failed: return "verification_failed";
    case FeatureStatus::cancelled: return "cancelled";
    case FeatureStatus::executed: return "executed";
    case FeatureStatus::execution_failed: return "execution_failed";
    }
    return "invalid";
}
} // namespace

// Adapt the host's synchronous callbacks without retaining borrowed addresses
// or implementing a second scheduling policy for foreign callers.
extern "C" int iisdkcore_request_feature(const iisdkcore_feature_node* nodes,size_t count,
        int mode,void* context,iisdkcore_feature_dispatch dispatch,iisdkcore_feature_visit visit) {
    if (!nodes || !count || !dispatch || !visit || mode<0 || mode>2) return 1;
    const auto invalid=[&](const char* message) {
        visit(context,"invalid","",-1,-1,0,0,message);
        return 1;
    };
    try {
        FeatureCatalog catalog;
        for (size_t i=0;i<count;++i) {
            const auto& node=nodes[i];
            if (!node.id || !*node.id || (node.count && !node.requires_ids)) return invalid("Invalid feature node");
            std::vector<std::string> requirements;
            for (size_t j=0;j<node.count;++j) {
                if (!node.requires_ids[j]) return invalid("Invalid dependency ID");
                requirements.emplace_back(node.requires_ids[j]);
            }
            FeatureAction action;
            if (node.actionable) {
                action=[=](std::stop_token)->ii::core::Result<void>{
                    const char* detail=nullptr;
                    int result=dispatch(context,i ? IISDKCORE_FEATURE_BUILD : IISDKCORE_FEATURE_EXECUTE,node.id,&detail);
                    if (result==0) return {};
                    return ii::core::fail(result==-2 ? ErrorCode::cancelled : ErrorCode::failed,
                                          detail ? detail : "Feature action failed");
                };
            }
            if (!i) {
                catalog.features[node.id]={std::move(requirements),std::move(action)};
                continue;
            }
            auto probe=[=](std::stop_token)->ii::core::Result<DependencyCheck>{
                const char* detail=nullptr;
                int state=dispatch(context,IISDKCORE_FEATURE_PROBE,node.id,&detail);
                if (state<0 || state>IISDKCORE_FEATURE_BLOCKED)
                    return ii::core::fail(state==-2 ? ErrorCode::cancelled : ErrorCode::failed,
                                          detail ? detail : "Invalid probe result");
                return DependencyCheck{static_cast<DependencyState>(state),detail ? detail : ""};
            };
            if (!catalog.dependencies.emplace(node.id,FeatureDependency{
                    std::move(requirements),std::move(probe),std::move(action)}).second)
                return invalid("Duplicate dependency ID");
        }
        auto result=request_feature(catalog,{nodes[0].id,static_cast<FeatureMode>(mode),{}});
        if (!result) return invalid(result.error().message.c_str());
        for (const auto& item:result->dependencies)
            visit(context,"dependency",item.id.c_str(),int(item.before.state),int(item.current.state),
                  item.buildable,item.build_attempted,item.current.detail.c_str());
        visit(context,status_name(result->status),result->subject.c_str(),-1,-1,0,0,
              result->error ? result->error->message.c_str() : "");
        return 0;
    } catch (...) { return invalid("Feature bridge failed"); }
}
