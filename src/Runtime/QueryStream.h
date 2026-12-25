#pragma once

#include "Query.h"
#include "Stream.h"
#include <algorithm>
#include <atomic>
#include <limits>
#include <mutex>
#include <vector>

namespace ii::runtime {

enum class QueryStreamErrorCode { stopped, invalid, exhausted, reentrant };
struct QueryStreamError final { QueryStreamErrorCode code; };
template<class T> using QueryStreamReply = std::expected<T, QueryStreamError>;
struct QueryStreamOptions final { std::size_t max_subscriptions = 16; };
struct QuerySubscriptionOptions final {
    std::size_t capacity = 64;
    OverflowPolicy overflow = OverflowPolicy::reject;
    std::size_t delivery_batch = 64;
    Priority priority = Priority::normal;
};
template<class T> struct QueryStreamEvent final {
    std::uint64_t sequence, revision;
    Clock::time_point produced;
    T value;
};
struct QuerySubscriptionStats final {
    std::size_t capacity = 0, pending = 0, high_watermark = 0;
    std::uint64_t revision = 1, matched = 0, filtered = 0, enqueued = 0,
                  delivered = 0, dropped = 0, rejected = 0, discarded = 0,
                  stale = 0, projection_failed = 0, callback_failed = 0,
                  dispatch_failed = 0;
    SubmitError last_dispatch = SubmitError::none;
    bool closed = false;
    std::uint64_t unaffected = 0;
};
struct QueryStreamPublish final {
    std::uint64_t sequence = 0;
    std::size_t visited = 0, filtered = 0, enqueued = 0, rejected = 0,
                stale = 0, projection_failed = 0, dispatch_failed = 0;
    std::exception_ptr first_failure;
    std::size_t unaffected = 0;
};
struct QueryStreamStats final {
    std::size_t cached_subscriptions = 0;
    std::uint64_t membership_rebuilds = 0;
};

// A typed, bounded, in-process live feed. A null projection filters a source;
// a present Output owns exactly the fields selected by that subscriber's query.
// publish() borrows Source only for that call and serializes producer selection.
template<class Query, class Source, class Output>
class QueryStream final {
    static_assert(std::copy_constructible<Query>);
    static_assert(std::is_nothrow_move_constructible_v<Output> &&
                  std::is_nothrow_move_assignable_v<Output>);
public:
    using Event = QueryStreamEvent<Output>;
    using Projector = std::function<std::optional<Output>(const Query&, const Source&)>;
    using Handler = std::function<void(Event)>;
    using Revision = QueryStreamReply<std::uint64_t>;
private:
    using Post = std::function<Submission(Task, Priority)>;
    struct Dispatcher final {
        Post function;
        Submission post(Task task, Priority priority) { return function(std::move(task), priority); }
    };
    struct RegistryEpoch final { std::atomic<bool> dirty{true}; };
    // Pending callbacks and the selection port independently pin the data.
    // Neither finalization nor a delayed query borrows a destroyed handle.
    struct Content final {
        std::mutex mutex;
        std::shared_ptr<const Query> selection;
        const QuerySubscriptionOptions options;
        // Indirection keeps arbitrary Output moves/destructors outside mutex.
        // The ring bounds live queued items; each projected item owns one node.
        std::vector<std::unique_ptr<Event>> entries;
        std::size_t head = 0, count = 0;
        std::uint64_t ticket = 0;
        bool scheduled = false;
        QuerySubscriptionStats statistics;
        Handler handler;
        Post dispatch;
        std::exception_ptr failure;
        std::atomic<bool> retired = false;
        std::shared_ptr<RegistryEpoch> registry;

        Content(Query query, Handler receiver, Post executor, QuerySubscriptionOptions bounds,
                   std::shared_ptr<RegistryEpoch> epoch)
            : selection(std::make_shared<const Query>(std::move(query))), options(bounds),
              entries(bounds.capacity), handler(std::move(receiver)), dispatch(std::move(executor)),
              registry(std::move(epoch)) {
            statistics.capacity = bounds.capacity;
        }
        Revision replace(const Query& query) {
            auto next = std::make_shared<const Query>(query);
            std::vector<std::unique_ptr<Event>> previous(options.capacity);
            std::uint64_t revision;
            {
                std::lock_guard lock(mutex);
                if (statistics.closed) return std::unexpected(QueryStreamError{QueryStreamErrorCode::stopped});
                if (statistics.revision == (std::numeric_limits<std::uint64_t>::max)())
                    return std::unexpected(QueryStreamError{QueryStreamErrorCode::exhausted});
                selection.swap(next);
                entries.swap(previous);
                statistics.discarded += count;
                statistics.pending = count = head = 0;
                revision = ++statistics.revision;
            }
            return revision; // old query and payload destructors run without the state lock
        }
        void cleanup() {
            {
                std::vector<std::unique_ptr<Event>> old_slots;
                std::shared_ptr<const Query> old_query;
                Handler old_handler;
                Post old_dispatch;
                std::exception_ptr old_failure;
                {
                    std::lock_guard lock(mutex);
                    old_slots.swap(entries); old_query.swap(selection);
                    old_handler.swap(handler); old_dispatch.swap(dispatch); std::swap(old_failure, failure);
                    statistics.discarded += count;
                    statistics.pending = count = head = 0;
                    statistics.closed = true;
                    scheduled = false;
                }
            }
            retired.store(true, std::memory_order_release);
            registry->dirty.store(true, std::memory_order_release);
        }
        QuerySubscriptionStats stats() {
            std::lock_guard lock(mutex);
            return statistics;
        }
    };
    struct Subscriber final {
        std::shared_ptr<Content> data;
        TaskScope lifetime;
        QueryPort<Query, Revision> queries;
        Subscriber(Query query, Handler receiver, Post executor, QuerySubscriptionOptions bounds,
                   std::shared_ptr<RegistryEpoch> epoch)
            : data(std::make_shared<Content>(std::move(query),std::move(receiver),
                   std::move(executor),bounds,std::move(epoch))),
              lifetime([content=data]{content->cleanup();}),
              queries([content=data](const Query& next){return content->replace(next);}) {}
        // A callback may own the final handle. Halt the batch immediately
        // and move cleanup to the last executing task instead of self-joining.
        void retire() {
            { std::lock_guard lock(data->mutex); data->statistics.closed=true; }
            queries.request_close();
            lifetime.retire();
        }
        ThreadResult close() {
            if (queries.is_current() || lifetime.is_current())
                return std::unexpected(ThreadError{ThreadErrorCode::self_join, {}});
            { std::lock_guard lock(data->mutex); data->statistics.closed = true; }
            if (auto result = queries.close(); !result) return result;
            return lifetime.close();
        }
        ThreadResult try_close() {
            if (queries.is_current() || lifetime.is_current())
                return std::unexpected(ThreadError{ThreadErrorCode::self_join, {}});
            { std::lock_guard lock(data->mutex); data->statistics.closed = true; }
            lifetime.request_close();
            if (auto result = queries.try_close(); !result) return result;
            return lifetime.try_close();
        }
    };
    // Executor cancellation destroys this ticket too, so a cancelled pump never
    // wedges admission. resume() or a later publish can retry the retained data.
    struct Ticket final {
        std::weak_ptr<Subscriber> owner;
        std::uint64_t generation;
        std::atomic<bool> released = false;
        Ticket(const std::shared_ptr<Subscriber>& state, std::uint64_t value)
            : owner(state), generation(value) {}
        ~Ticket() { release(); }
        void release() {
            if (released.exchange(true)) return;
            if (auto state = owner.lock()) {
                std::lock_guard lock(state->data->mutex);
                if (state->data->ticket == generation) state->data->scheduled = false;
            }
        }
    };
    static Submission schedule(const std::shared_ptr<Subscriber>& state) {
        Submission result{{}, SubmitError::stopped};
        (void)state->lifetime.run([&] {
            std::shared_ptr<Ticket> ticket;
            {
                std::lock_guard lock(state->data->mutex);
                if (state->data->statistics.closed) return;
                if (!state->data->count || state->data->scheduled) { result = {}; return; }
                ticket = std::make_shared<Ticket>(state, state->data->ticket + 1);
                ++state->data->ticket;
                state->data->scheduled = true;
            }
            // lifetime.run pins dispatch until this call returns; do not copy a
            // user endpoint under mutex (its copy constructor can reenter).
            Dispatcher executor{[&state](Task task, Priority priority) {
                return state->data->dispatch(std::move(task), priority);
            }};
            result = state->lifetime.sender().post(executor, [weak=std::weak_ptr<Subscriber>(state), ticket] {
                if (auto target = weak.lock()) drain(target, ticket);
            }, state->data->options.priority);
            if (!result) {
                ticket->release();
            }
            {
                std::lock_guard lock(state->data->mutex);
                if (!result) ++state->data->statistics.dispatch_failed;
                state->data->statistics.last_dispatch = result.error;
            }
        });
        return result;
    }
    static void drain(const std::shared_ptr<Subscriber>& state, const std::shared_ptr<Ticket>& ticket) {
        std::exception_ptr first_failure;
        for (std::size_t i = 0; i < state->data->options.delivery_batch; ++i) {
            std::unique_ptr<Event> next;
            {
                std::lock_guard lock(state->data->mutex);
                if (state->data->statistics.closed || !state->data->count) break;
                next.swap(state->data->entries[state->data->head]);
                state->data->head = (state->data->head + 1) % state->data->entries.size();
                state->data->statistics.pending = --state->data->count;
            }
            try { state->data->handler(std::move(*next)); }
            catch (...) {
                auto failure = std::current_exception();
                if (!first_failure) first_failure=failure;
                {
                    std::lock_guard lock(state->data->mutex);
                    ++state->data->statistics.callback_failed;
                    std::swap(state->data->failure, failure);
                }
                // Keep processing this bounded batch even on a single-slot
                // executor where posting a replacement pump would fail.
                continue;
            }
            { std::lock_guard lock(state->data->mutex); ++state->data->statistics.delivered; }
        }
        ticket->release();
        (void)schedule(state); // bounded batch; saturation is observable and retryable
        if (first_failure) std::rethrow_exception(first_failure);
    }

public:
    // Move-only ownership; removal waits for selection, delivery and captures.
    // Self-removal suppresses further delivery and defers capture destruction.
    class Subscription final {
        friend class QueryStream;
        std::shared_ptr<Subscriber> state_;
        explicit Subscription(std::shared_ptr<Subscriber> state) : state_(std::move(state)) {}
    public:
        Subscription(Subscription&& other) noexcept = default;
        Subscription& operator=(Subscription&& other) noexcept {
            if (this != &other) {
                if (state_ && !close()) state_->retire();
                state_ = std::move(other.state_);
            }
            return *this;
        }
        Subscription(const Subscription&) = delete;
        Subscription& operator=(const Subscription&) = delete;
        ~Subscription() { if (state_ && !close()) state_->retire(); }
        // Relinquish this handle without waiting for a producer or a receiver
        // to join itself. Their existing pins own the final capture cleanup.
        void retire() {
            auto state = std::move(state_);
            if (state) state->retire();
        }
        [[nodiscard]] ThreadResult close() const { return state_ ? state_->close() : ThreadResult{}; }
        [[nodiscard]] ThreadResult try_close() const { return state_ ? state_->try_close() : ThreadResult{}; }
        [[nodiscard]] QuerySubscriptionStats stats() const {
            return state_ ? state_->data->stats() : QuerySubscriptionStats{.closed=true};
        }
        [[nodiscard]] Submission resume() const {
            return state_ ? schedule(state_) : Submission{{}, SubmitError::stopped};
        }
        [[nodiscard]] std::exception_ptr failure() const {
            if (!state_) return {};
            std::lock_guard lock(state_->data->mutex);
            return state_->data->failure;
        }
        // The port itself remains valid until this handle is removed. A moved
        // handle has no port. QueryPort reports closed admission after close().
        [[nodiscard]] const QueryPort<Query, Revision>& queries() const {
            if (!state_) throw std::logic_error("moved QueryStream subscription has no query port");
            return state_->queries;
        }
    };

private:
    // A selection/projector can release the stream. The active publication
    // owns its snapshot, admission gate and projector through unwinding.
    struct Producer final {
        mutable std::mutex mutex_;
        std::mutex producer_;
        std::vector<std::shared_ptr<Subscriber>> subscribers_;
        std::shared_ptr<RegistryEpoch> registry_=std::make_shared<RegistryEpoch>();
        std::shared_ptr<const std::vector<std::shared_ptr<Subscriber>>> snapshot_;
        std::uint64_t membership_rebuilds_=0;
        std::shared_ptr<Projector> projector_;
        std::uint64_t sequence_ = 0;
        bool retiring=false;
        explicit Producer(Projector projector):projector_(std::make_shared<Projector>(std::move(projector))) {}
    };
public:
    explicit QueryStream(Projector selector, QueryStreamOptions options = {})
        : producer_state_(std::make_shared<Producer>(std::move(selector))),
          lifetime_([projector=producer_state_->projector_] { *projector=nullptr; }) {
        if (!*producer_state_->projector_ || !options.max_subscriptions || options.max_subscriptions > 4096)
            throw std::invalid_argument("invalid QueryStream projector or subscriber bounds");
        producer_state_->subscribers_.resize(options.max_subscriptions);
    }
    ~QueryStream() {
        if (close()) return;
        lifetime_.request_close();
        std::vector<std::shared_ptr<Subscriber>> targets;
        {
            std::lock_guard lock(producer_state_->mutex_);
            producer_state_->retiring=true;
            targets.swap(producer_state_->subscribers_);
        }
        for (const auto& target:targets) if (target) target->retire();
    }
    QueryStream(const QueryStream&) = delete;
    QueryStream& operator=(const QueryStream&) = delete;

    template<TaskExecutor Endpoint> requires std::copy_constructible<Endpoint>
    [[nodiscard]] QueryStreamReply<Subscription> subscribe_on(
        Endpoint endpoint, Query query, Handler handler, QuerySubscriptionOptions options = {}) {
        return subscribe_impl(std::move(query), std::move(handler),
            [endpoint=std::move(endpoint)](Task task, Priority priority) mutable {
                return endpoint.post(std::move(task), priority);
            }, options);
    }
    // Borrowed executor: it must outlive close(). EventLoop's overload instead
    // stores its weak Sender, so removing that loop is safe.
    template<TaskExecutor Executor>
    [[nodiscard]] QueryStreamReply<Subscription> subscribe(
        Executor& executor, Query query, Handler handler, QuerySubscriptionOptions options = {}) {
        return subscribe_impl(std::move(query), std::move(handler),
            [&executor](Task task, Priority priority) { return executor.post(std::move(task), priority); }, options);
    }
    [[nodiscard]] QueryStreamReply<Subscription> subscribe(
        EventLoop& executor, Query query, Handler handler, QuerySubscriptionOptions options = {}) {
        return subscribe_on(executor.sender(), std::move(query), std::move(handler), options);
    }
    [[nodiscard]] QueryStreamReply<QueryStreamPublish> publish(const Source& source) {
        auto all=[](const Query&,const Source&) { return true; };
        return publish_impl(source,all);
    }
    template<class Affected>
        requires std::predicate<Affected&,const Query&,const Source&>
    [[nodiscard]] QueryStreamReply<QueryStreamPublish> publish_changed(const Source& source,Affected&& affected) {
        return publish_impl(source,affected);
    }
    [[nodiscard]] QueryStreamStats stats() const {
        const auto owner=producer_state_;
        std::lock_guard lock(owner->mutex_);
        return {owner->snapshot_ ? owner->snapshot_->size() : 0,owner->membership_rebuilds_};
    }
private:
    template<class Affected>
    QueryStreamReply<QueryStreamPublish> publish_impl(const Source& source,Affected& affected) {
        const auto owner=producer_state_;
        if (lifetime_.is_current()) return std::unexpected(QueryStreamError{QueryStreamErrorCode::reentrant});
        QueryStreamReply<QueryStreamPublish> result = std::unexpected(QueryStreamError{QueryStreamErrorCode::stopped});
        (void)lifetime_.run([&] {
            std::lock_guard producer(owner->producer_);
            std::shared_ptr<const std::vector<std::shared_ptr<Subscriber>>> targets,previous;
            std::vector<std::shared_ptr<Subscriber>> retired;
            QueryStreamPublish report;
            {
                std::lock_guard lock(owner->mutex_);
                if (owner->sequence_ == (std::numeric_limits<std::uint64_t>::max)()) {
                    result = std::unexpected(QueryStreamError{QueryStreamErrorCode::exhausted}); return;
                }
                report.sequence = ++owner->sequence_;
                if (owner->registry_->dirty.exchange(false,std::memory_order_acq_rel)) {
                    try {
                        std::size_t active=0;
                        for (const auto& item:owner->subscribers_) if(item)
                            if(!item->data->retired.load(std::memory_order_acquire)) ++active;
                        auto next=std::make_shared<std::vector<std::shared_ptr<Subscriber>>>();
                        next->reserve(active); retired.reserve(owner->subscribers_.size());
                        for (auto& item:owner->subscribers_) if(item) {
                            if(item->data->retired.load(std::memory_order_acquire)) retired.push_back(std::move(item));
                            else next->push_back(item);
                        }
                        previous.swap(owner->snapshot_);
                        owner->snapshot_=std::move(next);
                        ++owner->membership_rebuilds_;
                    } catch (...) {
                        owner->registry_->dirty.store(true,std::memory_order_release);
                        throw;
                    }
                }
                targets = owner->snapshot_;
            }
            previous.reset(); retired.clear();
            const auto produced = Clock::now();
            for (const auto& target : *targets) {
                (void)target->lifetime.run([&] {
                    std::shared_ptr<const Query> selection;
                    std::uint64_t revision;
                    {
                        std::lock_guard lock(target->data->mutex);
                        if (target->data->statistics.closed) return;
                        selection = target->data->selection;
                        revision = target->data->statistics.revision;
                    }
                    ++report.visited;
                    std::optional<Output> projected;
                    try {
                        if (!std::invoke(affected,*selection,source)) {
                            std::lock_guard lock(target->data->mutex);
                            if (target->data->statistics.closed || revision!=target->data->statistics.revision) {
                                ++target->data->statistics.stale; ++report.stale;
                            } else {
                                ++target->data->statistics.unaffected; ++report.unaffected;
                            }
                            return;
                        }
                        projected = (*owner->projector_)(*selection, source);
                    }
                    catch (...) {
                        auto failure = std::current_exception();
                        if (!report.first_failure) report.first_failure = failure;
                        ++report.projection_failed;
                        {
                            std::lock_guard lock(target->data->mutex);
                            ++target->data->statistics.projection_failed;
                            std::swap(target->data->failure, failure);
                        }
                        return;
                    }
                    std::unique_ptr<Event> packet;
                    if (projected)
                        packet = std::make_unique<Event>(Event{report.sequence, revision, produced, std::move(*projected)});
                    std::unique_ptr<Event> retired;
                    {
                        std::lock_guard lock(target->data->mutex);
                        if (target->data->statistics.closed || revision != target->data->statistics.revision) {
                            ++target->data->statistics.stale; ++report.stale; return;
                        }
                        if (!packet) {
                            ++target->data->statistics.filtered; ++report.filtered; return;
                        }
                        ++target->data->statistics.matched;
                        if (target->data->count == target->data->entries.size()) {
                            if (target->data->options.overflow == OverflowPolicy::reject) {
                                ++target->data->statistics.rejected; ++report.rejected; return;
                            }
                            retired.swap(target->data->entries[target->data->head]);
                            target->data->head = (target->data->head + 1) % target->data->entries.size();
                            --target->data->count; ++target->data->statistics.dropped;
                        }
                        target->data->entries[(target->data->head + target->data->count) % target->data->entries.size()].swap(packet);
                        target->data->statistics.pending = ++target->data->count;
                        ++target->data->statistics.enqueued; ++report.enqueued;
                        target->data->statistics.high_watermark = (std::max)(target->data->count, target->data->statistics.high_watermark);
                    }
                    if (!schedule(target)) ++report.dispatch_failed;
                });
            }
            result = std::move(report);
        });
        return result;
    }
public:
    [[nodiscard]] ThreadResult close() {
        const auto owner=producer_state_;
        if (lifetime_.is_current()) return std::unexpected(ThreadError{ThreadErrorCode::self_join, {}});
        std::vector<std::shared_ptr<Subscriber>> targets;
        { std::lock_guard lock(owner->mutex_); targets = owner->subscribers_; }
        for (const auto& target : targets)
            if (target && (target->lifetime.is_current() || target->queries.is_current()))
                return std::unexpected(ThreadError{ThreadErrorCode::self_join, {}});
        if (auto result = lifetime_.close(); !result) return result;
        // Re-snapshot after the admission barrier includes concurrently accepted subscriptions.
        { std::lock_guard lock(owner->mutex_); targets = owner->subscribers_; }
        for (const auto& target : targets)
            if (target) if (auto result = target->close(); !result) return result;
        { std::lock_guard lock(owner->mutex_); owner->subscribers_.clear(); owner->snapshot_.reset(); }
        return {};
    }
private:
    QueryStreamReply<Subscription> subscribe_impl(Query query, Handler handler, Post dispatch,
                                                 QuerySubscriptionOptions options) {
        const auto owner=producer_state_;
        if (!handler || !options.capacity || options.capacity > 65536 || !options.delivery_batch ||
            options.delivery_batch > 65536 ||
            (options.overflow != OverflowPolicy::reject && options.overflow != OverflowPolicy::drop_oldest) ||
            (options.priority != Priority::high && options.priority != Priority::normal && options.priority != Priority::background))
            return std::unexpected(QueryStreamError{QueryStreamErrorCode::invalid});
        QueryStreamReply<Subscription> result = std::unexpected(QueryStreamError{QueryStreamErrorCode::stopped});
        (void)lifetime_.run([&] {
            auto state = std::make_shared<Subscriber>(std::move(query), std::move(handler), std::move(dispatch), options,owner->registry_);
            std::shared_ptr<Subscriber> retired;
            {
                std::lock_guard lock(owner->mutex_);
                if (owner->retiring) return;
                const auto slot = std::find_if(owner->subscribers_.begin(), owner->subscribers_.end(), [](const auto& value) {
                    return !value || value->data->retired.load(std::memory_order_acquire);
                });
                if (slot == owner->subscribers_.end()) {
                    result = std::unexpected(QueryStreamError{QueryStreamErrorCode::exhausted}); return;
                }
                retired.swap(*slot);
                *slot = state;
                owner->registry_->dirty.store(true,std::memory_order_release);
            }
            result = Subscription(std::move(state));
        });
        return result;
    }
    std::shared_ptr<Producer> producer_state_;
    TaskScope lifetime_;
};

} // namespace ii::runtime
