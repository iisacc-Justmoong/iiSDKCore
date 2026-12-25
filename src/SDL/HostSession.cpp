#include "HostSession.h"
#include <optional>
#include <mutex>

namespace ii::sdl {
namespace {
// A recursive hook must observe busy until the entire native operation,
// including an event-loop pump, has returned.
struct Guard final {
    bool& flag;
    explicit Guard(bool& value):flag(value){flag=true;}
    ~Guard(){flag=false;}
};
}

// The host handle can disappear from its own pump. The active call retains
// the hooks through the guard's destructor, then performs shutdown exactly
// once on the owner. No hook is run by a foreign worker on failed handoff.
struct HostSession::State final {
    explicit State(HostHooks value):hooks(std::move(value)) {}
    HostHooks hooks;
    const runtime::Thread::Id owner=runtime::Thread::current_id();
    std::mutex handoff;
    std::optional<runtime::EventLoop::Sender> sender;
    bool active=false,inside=false;

    ~State() {
        if (active && owner==runtime::Thread::current_id()) {
            active=false;
            try { (void)hooks.shutdown(); } catch (...) {}
        }
    }
};
HostSession::HostSession(HostHooks hooks):state_(std::make_shared<State>(std::move(hooks))) {
    if (!state_->hooks.initialize || !state_->hooks.pump || !state_->hooks.shutdown)
        throw std::invalid_argument("HostSession requires native hooks");
}
HostSession::~HostSession() {
    // A pump already holds a pin. Otherwise use its last owner-thread loop
    // for a final release. Explicit close() remains the shutdown barrier if
    // the event loop is no longer available.
    if (state_->owner!=runtime::Thread::current_id()) {
        std::optional<runtime::EventLoop::Sender> sender;
        { std::lock_guard lock(state_->handoff); sender=state_->sender; }
        if (sender) try { (void)sender->post([keep=std::move(state_)]{}); } catch (...) {}
    }
}
core::Result<void> HostSession::open() {
    const auto state=state_;
    if (state->owner!=runtime::Thread::current_id()) return core::fail(core::ErrorCode::wrong_executor,"Host must run on its owning thread");
    if (state->active || state->inside) return core::fail(core::ErrorCode::busy,"Host already active or reentrant");
    Guard guard(state->inside);
    try { auto result=state->hooks.initialize(); if (result) state->active=true; return result; }
    catch (...) { return core::fail(core::ErrorCode::failed,"Host initialization failed",std::current_exception()); }
}
core::Result<bool> HostSession::step(runtime::EventLoop& loop,runtime::PumpBudget budget) {
    const auto state=state_;
    if (state->owner!=runtime::Thread::current_id()) return core::fail(core::ErrorCode::wrong_executor,"Host must run on its owning thread");
    if (!state->active) return core::fail(core::ErrorCode::closed,"Host is not active");
    if (state->inside) return core::fail(core::ErrorCode::busy,"Reentrant host pump");
    Guard guard(state->inside);
    { std::lock_guard lock(state->handoff); state->sender=loop.sender(); }
    try { auto result=state->hooks.pump(); if (!result) return result; loop.poll(budget); return *result; }
    catch (...) { return core::fail(core::ErrorCode::failed,"Host pump failed",std::current_exception()); }
}
core::Result<void> HostSession::close() {
    const auto state=state_;
    if (state->owner!=runtime::Thread::current_id()) return core::fail(core::ErrorCode::wrong_executor,"Host must run on its owning thread");
    if (state->inside) return core::fail(core::ErrorCode::busy,"Reentrant host shutdown");
    if (!state->active) return {};
    state->active=false;
    Guard guard(state->inside);
    try { return state->hooks.shutdown(); }
    catch (...) { return core::fail(core::ErrorCode::failed,"Host shutdown failed",std::current_exception()); }
}
} // namespace ii::sdl
