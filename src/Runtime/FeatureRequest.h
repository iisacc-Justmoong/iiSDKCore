#pragma once
#include "../Core/Result/Result.h"
#include "../Process/Process.h"
#include <functional>
#include <map>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

namespace ii::runtime {
// A probe describes this installation, including any version/platform constraints.
// Only missing and incompatible may be remedied by an explicitly supplied builder.
enum class DependencyState { available, missing, incompatible, blocked };
struct DependencyCheck final {
    DependencyState state=DependencyState::blocked;
    std::string detail;
};

// The host owns all authority. Callbacks run synchronously on the caller's
// executor, must respect cancellation and return only after their work settles.
using FeatureAction = std::function<core::Result<void>(std::stop_token)>;
using DependencyProbe = std::function<core::Result<DependencyCheck>(std::stop_token)>;
struct FeatureDependency final {
    std::vector<std::string> requires_ids;
    DependencyProbe probe;
    FeatureAction build; // Empty for a prerequisite the host cannot provision.
};
struct Feature final {
    std::vector<std::string> requires_ids;
    FeatureAction execute; // May be omitted for inspection and preparation.
};
// Application-owned, immutable throughout a call. Serialize requests sharing
// mutable artifacts on the same host queue. No process-wide registration.
struct FeatureCatalog final {
    std::map<std::string, Feature> features;
    std::map<std::string, FeatureDependency> dependencies;
};

enum class FeatureMode { inspect, prepare, execute };
struct FeatureRequest final {
    std::string id;
    FeatureMode mode=FeatureMode::execute;
    std::stop_token stop;
};
enum class FeatureStatus {
    ready, needs_build, blocked, probe_failed, build_failed,
    verification_failed, cancelled, executed, execution_failed
};
// Ordered snapshots retain the initial diagnosis even on failure. An attempted
// build can have external effects even when the final state is not available.
struct DependencyReport final {
    std::string id;
    DependencyCheck before, current;
    bool buildable=false, build_attempted=false;
};
struct FeatureReport final {
    std::string feature;
    FeatureStatus status=FeatureStatus::ready;
    std::vector<DependencyReport> dependencies;
    std::string subject; // Failing dependency or feature ID, empty on success.
    std::optional<core::Error> error;
};

// Resolve only the selected graph. Invalid requests/registrations fail before
// callbacks. Operational failures return a report with the last known states.
// Inspect never builds. Prepare never dispatches. Execute dispatches once.
[[nodiscard]] core::Result<FeatureReport> request_feature(
    const FeatureCatalog& catalog, const FeatureRequest& request);

// Optional adapter for host-selected tools. Captures argv by value, uses no
// shell, drains output, and treats abnormal or nonzero termination as failure.
// The deadline is absolute. Construct a fresh action for each new deadline.
[[nodiscard]] FeatureAction process_dependency_builder(
    process::Launch launch, core::Deadline deadline={});
} // namespace ii::runtime
