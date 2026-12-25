#include "Thread.h"

#include <condition_variable>
#include <mutex>
#include <optional>

#if defined(__EMSCRIPTEN__)
#include <emscripten/threading.h>
#endif

namespace ii::runtime {
namespace {
struct Stopping {
    const void* state;
    Stopping* previous;
    static thread_local Stopping* current;
    explicit Stopping(const void* value):state(value),previous(current){current=this;}
    ~Stopping(){current=previous;}
    static bool contains(const void* value) {
        for(auto* entry=current;entry;entry=entry->previous) if(entry->state==value) return true;
        return false;
    }
};
thread_local Stopping* Stopping::current=nullptr;
ThreadResult failure(ThreadErrorCode code, std::exception_ptr cause = {}) {
    return std::unexpected(ThreadError{code, cause});
}
bool host_thread() noexcept {
#if defined(__EMSCRIPTEN__)
    return emscripten_is_main_browser_thread();
#else
    return false;
#endif
}
}

struct ThreadContext::State {
    mutable std::mutex mutex;
    std::condition_variable changed;
    bool stop = false;
    std::size_t stopping = 0;
    ThreadState status = ThreadState::idle;
    Thread::Id id;
    std::exception_ptr error;
    Thread::Work pending;
    std::shared_ptr<Task> stop_loop;
};

bool ThreadContext::stop_requested() const {
    std::lock_guard lock(state_.mutex);
    return state_.stop;
}
bool ThreadContext::wait_for(Clock::duration duration) const {
    std::unique_lock lock(state_.mutex);
    return state_.changed.wait_for(lock, duration, [&] { return state_.stop; });
}

struct Thread::Impl {
    mutable std::mutex owner;
    // The worker may release the public handle inside its final callback.
    std::shared_ptr<ThreadContext::State> state=std::make_shared<ThreadContext::State>();
    ThreadContext::State& control=*state;
    bool has_worker = false;
    bool joining = false;
#if !defined(__EMSCRIPTEN__) || defined(__EMSCRIPTEN_PTHREADS__)
    std::thread worker;
#endif

    ThreadResult launch(Work work, std::shared_ptr<Task> loop) {
        if (!Thread::supported()) return failure(ThreadErrorCode::unsupported);
        if (host_thread()) return failure(ThreadErrorCode::would_block);
        if (!work) return failure(ThreadErrorCode::invalid_work);
        std::exception_ptr previous_failure;
        std::unique_lock owner_lock(owner);
        if (has_worker) return failure(ThreadErrorCode::busy);
#if !defined(__EMSCRIPTEN__) || defined(__EMSCRIPTEN_PTHREADS__)
        // Publish the new run before its callback may inspect/reenter Thread.
        // The control block itself is reused across joined runs.
        std::unique_lock state_lock(control.mutex);
        control.pending.swap(work);
        try {
            worker = std::thread([state=state] {
                auto& control=*state;
                Work task;
                { std::lock_guard started(control.mutex); task.swap(control.pending); }
                ThreadContext context(control);
                std::exception_ptr error;
                try { task(context); } catch (...) { error = std::current_exception(); }
                task = nullptr; // release captures before publishing completion
                std::shared_ptr<Task> finished_loop;
                {
                    std::lock_guard finished(control.mutex);
                    finished_loop.swap(control.stop_loop);
                    control.error = error;
                    control.status = error ? ThreadState::failed : ThreadState::completed;
                }
                if (error && finished_loop) (*finished_loop)();
            });
        } catch (...) {
            // Captures are destroyed only after our locks have been released.
            control.pending.swap(work);
            return failure(ThreadErrorCode::start_failed, std::current_exception());
        }
        control.stop = false;
        control.status = ThreadState::running;
        control.id = worker.get_id();
        std::swap(previous_failure, control.error);
        control.stop_loop = std::move(loop);
        has_worker = true;
        return {};
#else
        (void)loop;
        return failure(ThreadErrorCode::unsupported);
#endif
    }

    ThreadResult result() const {
        std::lock_guard lock(control.mutex);
        if (control.error) return failure(ThreadErrorCode::work_failed, control.error);
        return {};
    }
};

Thread::Thread() : impl_(std::make_unique<Impl>()) {}
Thread::~Thread() {
    request_stop();
    auto result = join();
#if !defined(__EMSCRIPTEN__) || defined(__EMSCRIPTEN_PTHREADS__)
    // Explicit join still diagnoses self-join. A worker that cannot join
    // itself owns all remaining storage through the last callback.
    if (!result && impl_->worker.joinable()) impl_->worker.detach();
#else
    (void)result;
#endif
}
ThreadResult Thread::start(Work work) { return impl_->launch(std::move(work), {}); }
ThreadResult Thread::start(EventLoop& loop, PumpBudget budget) {
    auto state=loop.impl_;
    return impl_->launch([state,budget](ThreadContext&) { EventLoop::run_impl(state,budget); },
        std::make_shared<Task>([state]{EventLoop::stop_impl(state);}));
}
bool Thread::request_stop() {
    auto state=impl_->state;
    auto& control = *state;
    std::unique_lock lock(control.mutex);
    if (control.stop || (control.status != ThreadState::running && control.status != ThreadState::stop_requested))
        return false;
    control.stop = true;
    control.status = ThreadState::stop_requested;
    const auto loop=control.stop_loop;
    if (loop) ++control.stopping;
    control.changed.notify_all();
    lock.unlock();
    if (loop) {
        Stopping retiring(&control);
        (*loop)(); // can destroy user captures; no control lock
        lock.lock();
        --control.stopping;
        control.changed.notify_all();
    }
    return true;
}
ThreadResult Thread::join() {
    if (Stopping::contains(&impl_->control)) return failure(ThreadErrorCode::self_join);
    std::unique_lock lock(impl_->owner);
    if (!impl_->has_worker) return impl_->result();
    if (id() == current_id()) return failure(ThreadErrorCode::self_join);
    if (host_thread()) return failure(ThreadErrorCode::would_block);
    if (impl_->joining) return failure(ThreadErrorCode::busy);
#if !defined(__EMSCRIPTEN__) || defined(__EMSCRIPTEN_PTHREADS__)
    impl_->joining = true;
    lock.unlock();
    try {
        impl_->worker.join();
    } catch (...) {
        lock.lock();
        impl_->joining = false;
        return failure(ThreadErrorCode::join_failed, std::current_exception());
    }
    {
        std::unique_lock state(impl_->control.mutex);
        impl_->control.changed.wait(state,[&]{return impl_->control.stopping==0;});
    }
    lock.lock();
    impl_->joining = false;
    impl_->has_worker = false;
#endif
    return impl_->result();
}
bool Thread::joinable() const { std::lock_guard lock(impl_->owner); return impl_->has_worker; }
ThreadState Thread::state() const { std::lock_guard lock(impl_->control.mutex); return impl_->control.status; }
Thread::Id Thread::id() const { std::lock_guard lock(impl_->control.mutex); return impl_->control.id; }
Thread::Id Thread::current_id() noexcept { return std::this_thread::get_id(); }
bool Thread::supported() noexcept {
#if defined(__EMSCRIPTEN__)
    return emscripten_has_threading_support();
#else
    return true;
#endif
}

} // namespace ii::runtime
