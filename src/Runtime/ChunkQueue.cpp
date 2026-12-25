#include "ChunkQueue.h"
#include "Thread.h"
#include <algorithm>
#include <condition_variable>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>

namespace ii::runtime {
namespace detail {
struct ChunkTaskState final {
    ChunkWork work;
    ChunkSnapshot view;
    std::stop_source stop;
    std::condition_variable changed;
    std::size_t index=0,observers=0;
    bool paused=false,cancelled=false,failed=false,terminal=false;
};
struct ChunkQueueState final {
    // A bounded FIFO of slot indices, with one link per slot so pause,
    // cancellation and exhaustion can unlink a task in constant time.
    struct Lane final {
        static constexpr auto none=std::numeric_limits<std::size_t>::max();
        struct Link final { std::size_t previous=none,next=none; };
        std::vector<Link> links;
        std::size_t first=none,last=none,waiters=0;
        std::condition_variable available;
        explicit Lane(std::size_t capacity):links(capacity) {}
        bool empty() const noexcept { return first==none; }
        bool linked(std::size_t index) const noexcept {
            return first==index || links[index].previous!=none;
        }
        void append(std::size_t index) noexcept {
            links[index]={last,none};
            if (empty()) first=index;
            else links[last].next=index;
            last=index;
        }
        void remove(std::size_t index) noexcept {
            const auto [previous,next]=links[index];
            if (previous==none) first=next;
            else links[previous].next=next;
            if (next==none) last=previous;
            else links[next].previous=previous;
            links[index]={};
        }
        // Only a new runnable entry adds work for idle lanes. Reserve enough
        // wakeups to let them claim the newly available ranges in parallel.
        void set_runnable(std::size_t index,std::uint64_t items,std::uint64_t per_claim) noexcept {
            const bool runnable=items!=0;
            if (runnable==linked(index)) return;
            if (runnable) {
                append(index);
                const auto chunks=1+(items-1)/per_claim;
                for (auto wakeups=std::min<std::uint64_t>(waiters,chunks);wakeups>0;--wakeups)
                    available.notify_one();
            } else remove(index);
        }
        // A claim only rotates or removes existing work.
        void yield_turn(std::size_t index) noexcept {
            if (linked(index) && index!=last) {
                remove(index);
                append(index);
            }
        }
    };
    explicit ChunkQueueState(ChunkQueueOptions value)
        :options(std::move(value)),slots(options.capacity),
         cpu(options.cpu_workers?options.capacity:0),device(options.devices.empty()?0:options.capacity) {
        // The smallest device transfer limit gives a bound on how many
        // ranges the device lanes may need to claim from one task.
        for (const auto& lane:options.devices)
            min_device_items=std::min(min_device_items,std::uint64_t(lane.group_size)*lane.max_groups);
        free.reserve(slots.size());
        for (auto index=slots.size();index>0;--index) free.push_back(index-1);
    }
    ChunkQueueOptions options;
    std::mutex mutex;
    std::condition_variable drained;
    std::vector<std::shared_ptr<ChunkTaskState>> slots;
    std::vector<std::size_t> free;
    Lane cpu,device;
    std::uint64_t min_device_items=std::numeric_limits<std::uint64_t>::max();
    bool closing=false;
};
}
namespace {
using detail::ChunkQueueState;
using detail::ChunkTaskState;
using core::ErrorCode;
auto failure(ErrorCode code,const char* text) { return core::fail(code,text); }
struct CallbackScope final {
    static thread_local CallbackScope* current;
    ChunkQueueState* queue;
    CallbackScope* previous;
    explicit CallbackScope(ChunkQueueState* value):queue(value),previous(current) { current=this; }
    ~CallbackScope() { current=previous; }
    // Interrupt callbacks can synchronously enter another queue.
    static bool contains(const ChunkQueueState* value) {
        for (auto* scope=current;scope;scope=scope->previous) if(scope->queue==value) return true;
        return false;
    }
};
thread_local CallbackScope* CallbackScope::current=nullptr;
// Update the public snapshot and lane membership under the queue mutex.
void update(ChunkQueueState& q,const std::shared_ptr<ChunkTaskState>& task) {
    auto& v=task->view;
    const auto active=v.cpu_active+v.device_active+v.interrupts_active;
    if(task->failed || task->cancelled) {
        v.phase=active?ChunkPhase::cancelling:(task->failed?ChunkPhase::failed:ChunkPhase::cancelled);
    } else if(v.claimed_items==v.total_items && !active) v.phase=ChunkPhase::completed;
    else if(task->paused) v.phase=active?ChunkPhase::pausing:ChunkPhase::paused;
    else v.phase=v.claimed_items?ChunkPhase::running:ChunkPhase::queued;
    const auto remaining=q.closing || task->paused || task->cancelled || task->failed
        ? 0 : v.total_items-v.claimed_items;
    if (task->work.cpu) q.cpu.set_runnable(task->index,remaining,task->work.chunk_items);
    if (task->work.device)
        q.device.set_runnable(task->index,remaining,std::min<std::uint64_t>(task->work.chunk_items,q.min_device_items));
    const bool done=v.phase==ChunkPhase::completed || v.phase==ChunkPhase::cancelled || v.phase==ChunkPhase::failed;
    if(done && !task->terminal) {
        task->terminal=true;
        q.slots[task->index].reset();
        q.free.push_back(task->index);
        if (q.closing && q.free.size()==q.slots.size()) q.drained.notify_one();
    }
    ++v.revision;
    if (task->observers) task->changed.notify_all();
}
core::Error exception_error() {
    try { throw; }
    catch(const std::exception& e) { return {ErrorCode::failed,e.what(),std::current_exception()}; }
    catch(...) { return {ErrorCode::failed,"Chunk callback threw",std::current_exception()}; }
}
void run_lane(std::shared_ptr<ChunkQueueState> q,std::optional<std::size_t> device) {
    CallbackScope scope(q.get());
    auto& runnable=device?q->device:q->cpu;
    for(;;) {
        std::shared_ptr<ChunkTaskState> task;
        ChunkRange range;
        ChunkDispatch dispatch;
        {
            std::unique_lock lock(q->mutex);
            if (runnable.empty() && !q->closing) {
                ++runnable.waiters;
                runnable.available.wait(lock,[&]{return q->closing || !runnable.empty();});
                --runnable.waiters;
            }
            if(q->closing)return;
            task=q->slots[runnable.first];
            auto count=std::min<std::uint64_t>(task->work.chunk_items,task->view.total_items-task->view.claimed_items);
            if(device) {
                const auto lane=q->options.devices[*device];
                count=std::min<std::uint64_t>(count,std::uint64_t(lane.group_size)*lane.max_groups);
                dispatch.group_size=lane.group_size;
                dispatch.groups=static_cast<std::uint32_t>((count+lane.group_size-1)/lane.group_size);
                ++task->view.device_active;
            } else ++task->view.cpu_active;
            range={task->view.claimed_items,static_cast<std::uint32_t>(count)};
            dispatch.range=range;
            task->view.claimed_items+=count;
            update(*q,task);
            runnable.yield_turn(task->index);
        }
        core::Result<void> result;
        bool submitted=false;
        try {
            if(!device) result=task->work.cpu(range,task->stop.get_token());
            else {
                auto pending=task->work.device(*device,dispatch,task->stop.get_token());
                if(!pending) result=std::unexpected(pending.error());
                else if(!pending->wait) result=failure(ErrorCode::invalid_argument,"A submitted device operation requires a completion wait");
                else {
                    {
                        std::lock_guard lock(q->mutex);
                        ++task->view.device_submitted;++task->view.device_in_flight;submitted=true;
                        update(*q,task);
                    }
                    result=pending->wait();
                    bool collect=false;
                    {
                        std::lock_guard lock(q->mutex);
                        --task->view.device_in_flight;submitted=false;
                        collect=!task->cancelled && !task->failed;
                        update(*q,task);
                    }
                    if(result && collect && pending->collect) result=pending->collect();
                }
            }
        } catch(...) { result=std::unexpected(exception_error()); }
        bool stop=false;
        {
            std::lock_guard lock(q->mutex);
            if(device) {--task->view.device_active;if(submitted)--task->view.device_in_flight;}
            else --task->view.cpu_active;
            if(!result && !task->cancelled && !task->failed) {
                task->failed=true;task->view.error=result.error();stop=true;
            } else if(result && !task->cancelled && !task->failed) {
                task->view.completed_items+=range.count;++task->view.completed_chunks;
            }
            update(*q,task);
        }
        if(stop) { CallbackScope callback(q.get());task->stop.request_stop(); }
    }
}
}
struct ChunkQueue::Impl final {
    std::shared_ptr<ChunkQueueState> state;
    std::vector<std::thread> workers;
    std::mutex lifecycle;
    bool joined=false;
    // Each lane owns its state separately. Destruction inside a lane cannot
    // block it (or a sibling depending on it). The ordinary close path joins.
    ~Impl() {
        for (auto& worker:workers) if (worker.joinable()) worker.detach();
    }
    void stop() {
        {
            std::lock_guard lock(state->mutex);
            if (state->closing) return;
            state->closing=true;
        }
        state->cpu.available.notify_all();
        state->device.available.notify_all();
        // No more admissions: visit stable indices without allocating a
        // teardown batch. A stop callback may release its queue and ticket.
        for (std::size_t i=0;i<state->slots.size();++i) {
            std::shared_ptr<ChunkTaskState> task;
            {
                std::lock_guard lock(state->mutex);
                task=state->slots[i];
                if (!task) continue;
                task->cancelled=true;
                update(*state,task);
            }
            CallbackScope callback(state.get());
            task->stop.request_stop();
        }
    }
    explicit Impl(ChunkQueueOptions options) {
        if(!options.capacity || (!options.cpu_workers && options.devices.empty()) || !options.max_concurrent_interrupts)
            throw std::invalid_argument("Chunk queue needs bounded capacity, lanes, and interrupt capacity");
        for(const auto& lane:options.devices) if(!lane.group_size || !lane.max_groups)
            throw std::invalid_argument("Device group size and group limit must be positive");
        if (!Thread::supported())
            throw std::system_error(std::make_error_code(std::errc::operation_not_supported),
                                    "Chunk queue requires native or WASM pthread workers");
        state=std::make_shared<ChunkQueueState>(std::move(options));
        try {
            for(std::size_t i=0;i<state->options.cpu_workers;++i)workers.emplace_back(run_lane,state,std::nullopt);
            for(std::size_t i=0;i<state->options.devices.size();++i)workers.emplace_back(run_lane,state,i);
        } catch(...) {
            {std::lock_guard lock(state->mutex);state->closing=true;}
            state->cpu.available.notify_all();state->device.available.notify_all();
            for(auto& worker:workers)if(worker.joinable())worker.join();
            throw;
        }
    }
};
ChunkTicket::ChunkTicket(std::shared_ptr<ChunkQueueState> q,std::shared_ptr<ChunkTaskState> t):queue_(std::move(q)),task_(std::move(t)) {}
ChunkSnapshot ChunkTicket::snapshot() const {
    if(!queue_ || !task_)return {};
    std::lock_guard lock(queue_->mutex);return task_->view;
}
ChunkSnapshot ChunkTicket::wait_for_change(std::uint64_t revision,std::chrono::milliseconds timeout) const {
    if(!queue_ || !task_)return {};
    std::unique_lock lock(queue_->mutex);
    if(timeout.count()>0 && task_->view.revision==revision) {
        ++task_->observers;
        task_->changed.wait_for(lock,timeout,[&]{return task_->view.revision!=revision;});
        --task_->observers;
    }
    return task_->view;
}
core::Result<void> ChunkTicket::pause() const {
    if(!queue_ || !task_)return failure(ErrorCode::closed,"No task");
    std::lock_guard lock(queue_->mutex);
    if(task_->terminal || task_->cancelled || task_->failed)return failure(ErrorCode::closed,"Task is terminating");
    task_->paused=true;update(*queue_,task_);return {};
}
core::Result<void> ChunkTicket::resume() const {
    if(!queue_ || !task_)return failure(ErrorCode::closed,"No task");
    std::lock_guard lock(queue_->mutex);
    if(task_->terminal || task_->cancelled || task_->failed)return failure(ErrorCode::closed,"Task is terminating");
    task_->paused=false;update(*queue_,task_);return {};
}
core::Result<void> ChunkTicket::cancel() const {
    auto queue_=this->queue_; auto task_=this->task_;
    if(!queue_ || !task_)return failure(ErrorCode::closed,"No task");
    {
        std::lock_guard lock(queue_->mutex);
        if(task_->terminal)return failure(ErrorCode::closed,"Task is terminal");
        task_->cancelled=true;update(*queue_,task_);
    }
    { CallbackScope callback(queue_.get());task_->stop.request_stop(); }
    return {};
}
core::Result<void> ChunkTicket::interrupt(std::uint64_t type,std::span<const std::byte> bytes) const {
    auto queue_=this->queue_; auto task_=this->task_;
    if(!queue_ || !task_)return failure(ErrorCode::closed,"No task");
    {
        std::lock_guard lock(queue_->mutex);
        if(task_->terminal || task_->cancelled || task_->failed)return failure(ErrorCode::closed,"Task is terminating");
        if(!task_->work.interrupt)return failure(ErrorCode::unsupported,"Task has no interrupt handler");
        if(task_->view.interrupts_active>=queue_->options.max_concurrent_interrupts)
            return failure(ErrorCode::full,"Task interrupt capacity exhausted");
        ++task_->view.interrupts_active;update(*queue_,task_);
    }
    core::Result<void> result;
    { CallbackScope scope(queue_.get());
      try {result=task_->work.interrupt(type,bytes);}catch(...) {result=std::unexpected(exception_error());} }
    {
        std::lock_guard lock(queue_->mutex);
        --task_->view.interrupts_active;update(*queue_,task_);
    }
    return result;
}
// Preserve the public one-pointer layout. A callback may consume the last
// handle, so only execution state is shared, never the public object.
struct ChunkQueue::Owner final {
    std::shared_ptr<Impl> state;
};

ChunkQueue::ChunkQueue(ChunkQueueOptions options):owner_(std::make_unique<Owner>(std::make_shared<Impl>(std::move(options)))) {}
ChunkQueue::~ChunkQueue() { if(!close()) owner_->state->stop(); }
core::Result<ChunkTicket> ChunkQueue::submit(ChunkWork work) {
    if(!work.items || !work.chunk_items || (!work.cpu && !work.device))
        return failure(ErrorCode::invalid_argument,"Work requires items, a chunk size, and an implementation");
    auto q=owner_->state->state;
    if((work.cpu && !q->options.cpu_workers) || (work.device && q->options.devices.empty()))
        return failure(ErrorCode::unsupported,"Work implementation has no matching execution lane");
    auto task=std::make_shared<ChunkTaskState>();
    task->work=std::move(work);task->view.total_items=task->work.items;
    {
        std::lock_guard lock(q->mutex);
        if(q->closing)return failure(ErrorCode::closed,"Chunk queue is closing");
        if(q->free.empty())return failure(ErrorCode::full,"Chunk queue capacity exhausted");
        task->index=q->free.back();
        q->free.pop_back();
        q->slots[task->index]=task;
        update(*q,task);
    }
    return ChunkTicket(q,std::move(task));
}
core::Result<void> ChunkQueue::close() {
    const auto impl_=owner_->state;
    auto q=impl_->state;
    if(CallbackScope::contains(q.get()))return failure(ErrorCode::busy,"A queue callback cannot close its own queue");
    std::unique_lock life(impl_->lifecycle,std::try_to_lock);
    if(!life.owns_lock())return failure(ErrorCode::busy,"Chunk queue is already closing");
    if(impl_->joined)return {};
    impl_->stop();
    for(auto& worker:impl_->workers)if(worker.joinable())worker.join();
    {
        std::unique_lock lock(q->mutex);
        q->drained.wait(lock,[&]{return q->free.size()==q->slots.size();});
    }
    impl_->joined=true;return {};
}
} // namespace ii::runtime
