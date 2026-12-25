#pragma once
#include "Thread.h"
#include <concepts>

namespace ii::runtime {
// Owns submitted callbacks until their captures have been destroyed. Closing
// cancels queued work, waits for active work, then retires owned resources.
class TaskScope final {
    struct Impl;
    struct Job;
public:
    // A copyable admission endpoint. It never keeps the owner alive and safely
    // rejects deliveries after the owner's close/removal barrier. A sender
    // crosses a producer boundary: executor exceptions become unavailable.
    class Sender final {
    public:
        template<TaskExecutor Executor>
        [[nodiscard]] Submission post(Executor& executor, Task task,
                                      Priority priority=Priority::normal) const {
            return TaskScope::admit(owner_.lock(),std::move(task),[&](Task job) {
                return executor.post(std::move(job),priority);
            });
        }
        template<TimedTaskExecutor Executor>
        [[nodiscard]] Submission at(Executor& executor, Clock::time_point deadline, Task task,
                                    Priority priority=Priority::normal) const {
            return TaskScope::admit(owner_.lock(),std::move(task),[&](Task job) {
                return executor.at(deadline,std::move(job),priority);
            });
        }
    private:
        friend class TaskScope;
        explicit Sender(const std::shared_ptr<Impl>& owner):owner_(owner){}
        std::weak_ptr<Impl> owner_;
    };
    explicit TaskScope(Task cleanup = {});
    ~TaskScope();
    TaskScope(const TaskScope&) = delete;
    TaskScope& operator=(const TaskScope&) = delete;
    TaskScope(TaskScope&&) = delete;
    TaskScope& operator=(TaskScope&&) = delete;

    template<class Executor>
    [[nodiscard]] Submission post(Executor& executor, Task task,
                                  Priority priority = Priority::normal) const
        requires TaskExecutor<Executor> {
        return admit(impl_,std::move(task),[&](Task job) {
            return executor.post(std::move(job),priority);
        },CallbackFailurePolicy::propagate);
    }
    // Timed one-shot work has the same removal barrier as immediate work.
    template<TimedTaskExecutor Executor>
    [[nodiscard]] Submission at(Executor& executor, Clock::time_point deadline, Task task,
                                Priority priority = Priority::normal) const {
        return admit(impl_,std::move(task),[&](Task job) {
            return executor.at(deadline,std::move(job),priority);
        },CallbackFailurePolicy::propagate);
    }
    // A synchronous operation participates in the same lifetime boundary.
    [[nodiscard]] SubmitError run(Task task) const;
    // Stop admission and cancel queued work without waiting for active work.
    // Capture destructors still run synchronously; close() is the final barrier.
    void request_close() const;
    // Permanent removal without a blocking barrier. The last active callback
    // or capture runs cleanup. Use close() when teardown must be observed.
    void retire() const;
    [[nodiscard]] ThreadResult close() const;
    // Close admission/cancel queued work and finish only if all callbacks,
    // captures and executor slots have retired. Never wait for active work.
    [[nodiscard]] ThreadResult try_close() const;
    [[nodiscard]] bool is_current() const noexcept;
    [[nodiscard]] bool closed() const;
    [[nodiscard]] Sender sender() const { return Sender(impl_); }
private:
    std::shared_ptr<Impl> impl_;
    // The synchronous owner API keeps inline execution and rejection
    // exceptions visible to its caller. A weak Sender converts a throw to
    // an explicit status. Job destruction releases accounting on both paths.
    template<class Submit>
    static Submission admit(std::shared_ptr<Impl> owner, Task task, Submit submit,
                             CallbackFailurePolicy policy=CallbackFailurePolicy::isolate) {
        if (!task) return {{},SubmitError::invalid};
        if (!owner) return {{},SubmitError::stopped};
        try {
            const auto job=prepare(owner,std::move(task));
            if (!job) return {{},SubmitError::stopped};
            auto submitted=submit(callback(job));
            registered(job,submitted.token);
            return submitted;
        } catch (...) {
            if (policy==CallbackFailurePolicy::propagate) throw;
            return {{},SubmitError::unavailable};
        }
    }
    std::shared_ptr<Job> prepare(Task) const;
    static std::shared_ptr<Job> prepare(const std::shared_ptr<Impl>&,Task);
    static Task callback(const std::shared_ptr<Job>&);
    static void registered(const std::shared_ptr<Job>&, TaskToken);
    [[nodiscard]] ThreadResult finish(bool wait) const;
};
} // namespace ii::runtime
