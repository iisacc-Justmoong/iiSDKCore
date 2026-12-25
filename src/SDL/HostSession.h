#pragma once
#include "../Core/Result/Result.h"
#include "../Runtime/Thread.h"
#include <memory>

namespace ii::sdl {
struct HostHooks final {
    std::function<core::Result<void>()> initialize;
    std::function<core::Result<bool>()> pump; // false: native host requests exit
    std::function<core::Result<void>()> shutdown;
};
// SDL2/SDL3 embedding boundary. Caller supplies actual native SDK operations;
// no SDK is linked and no absent backend is reported as initialized.
class HostSession final {
public:
    explicit HostSession(HostHooks hooks);
    ~HostSession();
    HostSession(const HostSession&)=delete;
    HostSession& operator=(const HostSession&)=delete;
    [[nodiscard]] core::Result<void> open();
    [[nodiscard]] core::Result<bool> step(runtime::EventLoop& loop,runtime::PumpBudget budget={});
    [[nodiscard]] core::Result<void> close();
private:
    struct State;
    std::shared_ptr<State> state_;
};
} // namespace ii::sdl
