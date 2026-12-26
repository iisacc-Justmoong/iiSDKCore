#include <iiSDKCore>
#include <filesystem>
#include <iostream>
#include <stdexcept>

namespace {
using namespace ii::runtime;
using ii::core::Result;
using enum DependencyState;
void check(bool ok, const char* what) {
    if (!ok) throw std::runtime_error(what);
}

// One user action needs two tools with a shared prerequisite. Unrelated broken
// registrations must not interfere with the requested feature.
void exercise() {
    FeatureCatalog catalog;
    int runs=0, probes=0;
    std::vector<std::string> built;
    auto base=missing, codec=incompatible, model=available;
    auto add=[&](std::string name, DependencyState& state, std::vector<std::string> needs) {
        catalog.dependencies[name]={std::move(needs),
            [&](std::stop_token)->Result<DependencyCheck>{++probes;return DependencyCheck{state,"version"};},
            [&,name](std::stop_token)->Result<void>{built.push_back(name);state=available;return {};}};
    };
    add("common",base,{});
    add("encoder",codec,{"common"});
    add("model",model,{"common"});
    catalog.dependencies["unrelated"]={{"unregistered"},{},{}};
    catalog.features["video"]={{"encoder","model","encoder"},[&](std::stop_token)->Result<void>{++runs;return {};}};
    auto report=request_feature(catalog,{"video",FeatureMode::inspect});
    check(report && report->status==FeatureStatus::needs_build && report->dependencies.size()==3 &&
          report->dependencies.front().id=="common" && probes==3 && built.empty() && !runs,"inspect changed state");
    model=blocked;
    report=request_feature(catalog,{"video"});
    check(report && report->status==FeatureStatus::blocked && built.empty() && !runs,"partial build before blocker");
    model=available;
    report=request_feature(catalog,{"video"});
    check(report && report->status==FeatureStatus::executed && runs==1 &&
          built==std::vector<std::string>{"common","encoder"},"wrong build order");
    const auto& first=report->dependencies.front();
    check(first.before.state==missing && first.current.state==available && first.build_attempted,"lost initial deficit");
    check(request_feature(catalog,{"video"})->status==FeatureStatus::executed && runs==2 && built.size()==2,"rebuilt ready inputs");
    auto& common=catalog.dependencies.at("common");
    base=missing;
    common.build=[](std::stop_token)->Result<void>{return {};};
    check(request_feature(catalog,{"video"})->status==FeatureStatus::verification_failed && runs==2,"trusted build exit");
    common.build=[](std::stop_token)->Result<void>{return ii::core::fail(ii::core::ErrorCode::failed,"build log");};
    report=request_feature(catalog,{"video"});
    check(report && report->status==FeatureStatus::build_failed && report->error->message=="build log" &&
          report->subject=="common" && runs==2,"lost build diagnostic");
    common.build={};
    check(request_feature(catalog,{"video"})->status==FeatureStatus::blocked && runs==2,"missing builder");
    common.probe=[](std::stop_token)->Result<DependencyCheck>{throw std::runtime_error("probe broke");};
    check(request_feature(catalog,{"video"})->status==FeatureStatus::probe_failed && runs==2,"probe exception escaped");
    common.requires_ids={"encoder"};
    auto cycle=request_feature(catalog,{"video"});
    check(!cycle && cycle.error().code==ii::core::ErrorCode::cycle,"did not reject cycle");
    common.requires_ids={"unknown"};
    check(!request_feature(catalog,{"video"}) && !request_feature(catalog,{"unknown"}),"unregistered action");
    std::stop_source cancel;
    cancel.request_stop();
    check(request_feature(catalog,{"video",FeatureMode::execute,cancel.get_token()})->status==FeatureStatus::cancelled,"ignored cancellation");
}

// Building a prerequisite can satisfy a dependent or invalidate an earlier
// result. Re-evaluate before building and before handing control to the app.
void revalidation() {
    FeatureCatalog c;
    bool a=false,b=false;int calls=0;
    auto probe=[](bool& present){return [&](std::stop_token)->Result<DependencyCheck>{
        return DependencyCheck{present?available:missing,{}};};};
    c.dependencies["a"]={{},probe(a),[&](std::stop_token)->Result<void>{a=b=true;return {};}};
    c.dependencies["b"]={{"a"},probe(b),[&](std::stop_token)->Result<void>{++calls;return {};}};
    c.features["go"]={{"b"},[&](std::stop_token)->Result<void>{++calls;return {};}};
    check(request_feature(c,{"go",FeatureMode::prepare})->status==FeatureStatus::ready && !calls,"unnecessary build or dispatch");
    b=false;
    c.dependencies["b"].build=[&](std::stop_token)->Result<void>{b=true;a=false;return {};};
    check(request_feature(c,{"go"})->status==FeatureStatus::verification_failed && !calls,"ran after prerequisite regressed");
    std::stop_source source;
    c.dependencies["a"].build=[&](std::stop_token)->Result<void>{a=true;source.request_stop();return {};};
    check(request_feature(c,{"go",FeatureMode::execute,source.get_token()})->status==FeatureStatus::cancelled && !calls,"ran after cancellation");
}

// The test creates its own artifact using the explicitly supplied build tool.
void process_build(const std::filesystem::path& cmake,const std::filesystem::path& artifact) {
    if (!ii::process::capabilities().launch) return;
    std::filesystem::remove(artifact);
    FeatureCatalog c;
    c.dependencies["tool"]={{},[&](std::stop_token)->Result<DependencyCheck>{
        return DependencyCheck{std::filesystem::is_regular_file(artifact)?available:missing,{}};},
        process_dependency_builder({.arguments={cmake.string(),"-E","touch",artifact.string()}})};
    c.features["export"]={{"tool"},{}};
    auto report=request_feature(c,{"export",FeatureMode::prepare});
    check(report && report->status==FeatureStatus::ready && std::filesystem::remove(artifact),"real builder did not prepare artifact");
    c.dependencies["tool"].build=process_dependency_builder({.arguments={cmake.string(),"-E","false"}});
    check(request_feature(c,{"export",FeatureMode::prepare})->status==FeatureStatus::build_failed,"ignored nonzero exit");
}
}
int main(int argc,char** argv) try {
    check(argc==3,"expected tool and test artifact");
    exercise(); revalidation(); process_build(argv[1],argv[2]);
} catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
