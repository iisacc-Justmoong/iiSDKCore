#include "FeatureRequest.h"
#include "../Graph/DependencyGraph.h"
#include <exception>
#include <filesystem>
#include <utility>

namespace ii::runtime {
namespace {
using core::ErrorCode;
using core::Result;

// Discover iteratively so deep catalogs do not consume the call stack. Allocate
// graph slots only for reachable entries and coalesce duplicate requirements.
Result<std::vector<std::string>> resolve(const FeatureCatalog& catalog,const Feature& feature) {
    std::vector<std::string> ids;
    std::map<std::string,std::size_t> indices;
    auto include=[&](const auto& names) {
        for (const auto& name:names)
            if (indices.emplace(name,ids.size()).second) ids.push_back(name);
    };
    include(feature.requires_ids);
    if (ids.empty()) return ids;
    for (std::size_t i=0;i<ids.size();++i) {
        auto it=catalog.dependencies.find(ids[i]);
        if (ids[i].empty() || it==catalog.dependencies.end())
            return core::fail(ErrorCode::not_found,"Unknown feature dependency: "+ids[i]);
        if (!it->second.probe)
            return core::fail(ErrorCode::invalid_argument,"Missing dependency probe: "+ids[i]);
        include(it->second.requires_ids);
    }
    graph::DependencyGraph graph(ids.size());
    std::vector<graph::NodeId> nodes;
    for (std::size_t i=0;i<ids.size();++i) {
        auto node=graph.add();
        if (!node) return std::unexpected(node.error());
        nodes.push_back(*node);
    }
    for (std::size_t i=0;i<ids.size();++i) {
        for (const auto& prerequisite:catalog.dependencies.at(ids[i]).requires_ids) {
            auto edge=graph.connect(nodes[indices.at(prerequisite)],nodes[i]);
            if (!edge && edge.error().code!=ErrorCode::already_exists) {
                if (edge.error().code==ErrorCode::cycle)
                    return core::fail(ErrorCode::cycle,"Dependency cycle: "+ids[i]+" requires "+prerequisite);
                return std::unexpected(edge.error());
            }
        }
    }
    auto order=graph.order();
    if (!order) return std::unexpected(order.error());
    std::vector<std::string> result;
    for (const auto node:*order) result.push_back(std::move(ids[node.slot]));
    return result;
}

// Preserve the original cause without allowing an application callback to
// unwind past the request boundary or trigger an implicit retry.
template<class Callback>
auto invoke_host(const Callback& callback,std::stop_token stop) -> decltype(callback(stop)) {
    try { return callback(stop); }
    catch (const std::exception& e) { return core::fail(ErrorCode::failed,e.what(),std::current_exception()); }
    catch (...) { return core::fail(ErrorCode::failed,"Feature callback threw",std::current_exception()); }
}
} // namespace

Result<FeatureReport> request_feature(const FeatureCatalog& catalog,const FeatureRequest& request) {
    FeatureReport report;
    report.feature=request.id;
    const auto fail=[&](FeatureStatus status,const std::string& id,core::Error error) {
        report.status=error.code==ErrorCode::cancelled ? FeatureStatus::cancelled : status;
        report.subject=id;
        report.error=std::move(error);
    };
    const auto stopped=[&](const std::string& id) {
        if (!request.stop.stop_requested()) return false;
        fail(FeatureStatus::cancelled,id,{ErrorCode::cancelled,"Feature request cancelled"});
        return true;
    };
    if (stopped(request.id)) return report;
    const auto selected=catalog.features.find(request.id);
    if (request.id.empty() || selected==catalog.features.end())
        return core::fail(ErrorCode::not_found,"Unknown feature: "+request.id);
    const auto& feature=selected->second;
    if (request.mode!=FeatureMode::inspect && request.mode!=FeatureMode::prepare && request.mode!=FeatureMode::execute)
        return core::fail(ErrorCode::invalid_argument,"Invalid feature mode");
    if (request.mode==FeatureMode::execute && !feature.execute)
        return core::fail(ErrorCode::invalid_argument,"No execution handler for "+request.id);
    auto order=resolve(catalog,feature);
    if (!order) return std::unexpected(order.error());

    // Probe the full closure before allowing side effects. An unbuildable
    // requirement prevents even independent builders from running.
    auto probe=[&](DependencyReport& item) {
        if (stopped(item.id)) return false;
        auto check=invoke_host(catalog.dependencies.at(item.id).probe,request.stop);
        if (!check) {
            fail(FeatureStatus::probe_failed,item.id,check.error());
            return false;
        }
        item.current=std::move(*check);
        return !stopped(item.id);
    };
    report.dependencies.reserve(order->size());
    for (const auto& id:*order) {
        auto& item=report.dependencies.emplace_back();
        item.id=id;
        item.buildable=bool(catalog.dependencies.at(id).build);
        if (!probe(item)) return report;
        item.before=item.current;
    }
    const auto blocked=[&](const DependencyReport& item) {
        const auto state=item.current.state;
        if (state==DependencyState::available ||
            (item.buildable && (state==DependencyState::missing || state==DependencyState::incompatible)))
            return false;
        fail(FeatureStatus::blocked,item.id,{ErrorCode::unsupported,
            item.current.detail.empty() ? "Dependency cannot be prepared" : item.current.detail});
        return true;
    };
    bool needs_build=false;
    for (const auto& item:report.dependencies) {
        if (blocked(item)) return report;
        needs_build|=item.current.state!=DependencyState::available;
    }
    if (request.mode==FeatureMode::inspect) {
        report.status=needs_build ? FeatureStatus::needs_build : FeatureStatus::ready;
        return report;
    }
    const auto verify=[&](DependencyReport& item) {
        if (!probe(item)) return false;
        if (item.current.state==DependencyState::available) return true;
        fail(FeatureStatus::verification_failed,item.id,{ErrorCode::failed,
            item.current.detail.empty() ? "Dependency still unavailable after build" : item.current.detail});
        return false;
    };
    bool changed=false;
    for (auto& item:report.dependencies) {
        // Earlier builders can provide or invalidate another dependency.
        if (changed && !probe(item)) return report;
        if (item.current.state==DependencyState::available) continue;
        if (blocked(item) || stopped(item.id)) return report;
        item.build_attempted=true;
        auto built=invoke_host(catalog.dependencies.at(item.id).build,request.stop);
        if (!built) {
            fail(FeatureStatus::build_failed,item.id,built.error());
            return report;
        }
        changed=true;
        if (!verify(item)) return report;
    }
    // A later install may have replaced an earlier artifact. Never dispatch
    // based solely on the builder's exit code or loop on a failed verification.
    if (changed) for (auto& item:report.dependencies) if (!verify(item)) return report;
    if (stopped(request.id) || request.mode==FeatureMode::prepare) return report;
    auto executed=invoke_host(feature.execute,request.stop);
    if (!executed) fail(FeatureStatus::execution_failed,request.id,executed.error());
    else report.status=FeatureStatus::executed;
    return report;
}

FeatureAction process_dependency_builder(process::Launch launch,core::Deadline deadline) {
    return [launch=std::move(launch),deadline](std::stop_token stop)->Result<void>{
        if (stop.stop_requested()) return core::fail(ErrorCode::cancelled,"Dependency build cancelled");
        if (deadline.expired()) return core::fail(ErrorCode::failed,"Dependency build deadline expired");
        if (launch.arguments.empty() || !std::filesystem::path(launch.arguments.front()).is_absolute())
            return core::fail(ErrorCode::invalid_argument,"Dependency builder requires an absolute executable path");
        auto child=process::Process::start(launch);
        if (!child) return std::unexpected(child.error());
        auto outcome=child->communicate({},{.stop=stop,.deadline=deadline,.output_limit=0,.error_limit=4096});
        if (!outcome) return std::unexpected(outcome.error());
        const auto& exit=outcome->exit;
        if (exit.reason==process::ExitReason::cancelled) return core::fail(ErrorCode::cancelled,"Dependency build cancelled");
        if (exit.reason==process::ExitReason::exited && exit.code==0) return {};
        std::string message="Dependency build ";
        if (exit.reason==process::ExitReason::timed_out) message+="timed out";
        else if (exit.reason==process::ExitReason::signaled) message+="signal "+std::to_string(exit.signal);
        else message+="exit "+std::to_string(exit.code);
        if (!outcome->error.empty())
            message+=": "+std::string(reinterpret_cast<const char*>(outcome->error.data()),outcome->error.size());
        return core::fail(ErrorCode::failed,std::move(message));
    };
}
} // namespace ii::runtime
