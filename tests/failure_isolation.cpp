#include <iiSDKCore/Runtime/EventLoop.h>
#include <iiSDKCore/Runtime/FrameLoop.h>
#include <iiSDKCore/Runtime/HostLoop.h>
#include <iiSDKCore/Runtime/QueryStream.h>
#include <iiSDKCore/Runtime/ChunkQueue.h>
#include <iiSDKCore/IO/AsyncIO.h>
#include "file_fixture.h"
#include <chrono>
#include <future>
#include <iostream>
#include <stdexcept>

using namespace ii::runtime;
using namespace std::chrono_literals;

namespace {
void check(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

// Keep this independent of a window system. A thrown non-standard exception
// must release the failed slot before the next accepted callback runs.
void independent_events() {
    EventLoop loop(2);
    int completed=0;
    auto failed=loop.post([] { throw 37; });
    auto healthy=loop.post([&] { ++completed; });
    check(failed && healthy && loop.post([]{}).error==SubmitError::full,"bounded admission");
    check(loop.poll({8,1s})==2 && completed==1,"throwing event interrupted the batch");
    check(!failed.token.pending() && loop.stats().pending==0,"failed event retained a slot");
    check(bool(loop.post([&]{++completed;})) && loop.poll()==1 && completed==2,"slot reuse");
}

// Watch, read and write share dispatch but own independent callbacks. The
// fixture is provisioned only for this test and removed after the last alias.
void independent_io() {
    using namespace ii::io;
    struct Fixture {
        std::filesystem::path path=std::filesystem::current_path()/
            ("failure-io-"+std::to_string(Clock::now().time_since_epoch().count()));
        ~Fixture() { std::error_code ignored; std::filesystem::remove(path, ignored); }
    } file;
    auto channel=ii::testing::open_file(file.path,{Access::read_write, Creation::create_new}).value();
    EventLoop loop(4);
    bool continued=false;
    auto watch=loop.watch(channel,Interest::writable,[](auto){throw std::runtime_error("watch");});
    auto write=loop.write(channel,Write{Buffer(8)},[](auto){throw 2;});
    auto read=loop.read(channel,Read{Buffer(8)},[](auto){throw 3;});
    auto end=loop.post([&]{continued=true;});
    check(watch && write && read && end && loop.poll({8,1s})==4,"I/O fanout");
    check(continued && loop.failure_count()==3 && loop.stats().pending==0,"I/O failure isolation");
    check(bool(loop.take_failure()) && !loop.take_failure(),"bounded diagnostic");
    check(bool(channel.close()),"fixture close");
}

// The old propagation policy remains available, but production hosts must
// keep pumping unrelated callbacks even when a repeating task fails.
void repeated_and_hosted() {
    EventLoop loop(6);
    auto host=std::make_unique<HostLoop>(loop,[]() noexcept {});
    auto repeated=loop.every(1ms,[]{throw 42;});
    auto signal=loop.on_signal([]{throw 43;});
    auto slice=loop.realtime({.period=100ms,.deadline=100ms,.runtime=5ms},[](auto const&)->SliceResult{throw 44;});
    check(repeated && signal && slice && loop.sender().signal(signal.token,Clock::now()),"repeating work accepted");
    std::this_thread::sleep_for(2ms);
    bool delivered=false;
    (void)loop.post([&]{host.reset();});
    (void)loop.post([&]{delivered=true;});
    loop.poll({12,1s});
    check(delivered && !HostLoop::is_current_thread() && !repeated.token.pending() &&
          !slice.token.pending() && !signal.token.pending() && loop.failure_count()==3,"repeating work retired");
    auto unowned=std::make_unique<EventLoop>();
    auto weak=unowned->sender();
    (void)unowned->post([&]{unowned.reset();});
    check(unowned->poll()==1 && weak.post([]{}).error==SubmitError::stopped,"loop released in dispatch");
}

// A third-party executor can reject by throwing before it owns a job.
// Normalize that boundary just like native monitor startup.
void throwing_admission() {
    struct Unavailable {
        Submission post(Task,Priority) { throw std::runtime_error("temporarily offline"); }
        Submission at(Clock::time_point,Task,Priority) { throw 24; }
    } broken;
    TaskScope scope;
    check(scope.sender().post(broken,[]{}).error==SubmitError::unavailable &&
          scope.sender().at(broken,Clock::now(),[]{}).error==SubmitError::unavailable &&
          scope.try_close().has_value(),"submission exception escaped or wedged a scope");
    EventLoop loop;
    QueryStream<int,int,int> feed([](int,int input){return std::optional<int>(input);});
    auto failed=feed.subscribe(broken,0,[](auto){});
    int delivered=0;
    auto healthy=feed.subscribe(loop,0,[&](auto event) {
        if (event.value==1) throw 31;
        delivered=event.value;
    });
    auto first=feed.publish(1);
    auto second=feed.publish(2);
    loop.poll({8,1s});
    check(first && second && first->dispatch_failed==1 && failed->stats().dispatch_failed==2 &&
          healthy->stats().callback_failed==1 && delivered==2 && loop.failure_count()==1,
          "a failed subscriber blocked another event");
}

// Frame delivery may own the last reference to a view. An exception retires
// just one tick, and removal from the following tick stops later phases.
void frame_retirement() {
    EventLoop loop;
    auto frames=std::make_unique<FrameLoop>(loop);
    bool continued=false;
    (void)frames->add([](auto const&){throw 12;},{.phase=FramePhase::begin});
    (void)frames->add([&](auto const&){continued=true;},{.phase=FramePhase::end});
    auto report=frames->step();
    check(continued && report.callbacks==2 && frames->stats().failed_ticks==1,"failed frame isolation");
    check(loop.failure_count()==1 && bool(loop.take_failure()),"frame diagnostic unavailable");
    continued=false;
    (void)frames->add([&](auto const&){frames.reset();},{.phase=FramePhase::input});
    (void)frames->step();
    check(!frames && !continued,"frame pump survived last release");
}

// Self-close remains a rejected synchronous barrier. Destruction closes
// admission and leaves task-owned state alive until the callback unwinds.
void callback_retirement() {
    EventLoop loop;
    bool inside=false,cleaned=false,too_early=false;
    auto scope=std::make_unique<TaskScope>([&]{cleaned=true;too_early=inside;});
    auto sender=scope->sender();
    (void)scope->post(loop,[&]{inside=true;scope.reset();inside=false;});
    (void)scope->post(loop,[&]{too_early=true;});
    loop.poll({8,1s});
    check(cleaned && !too_early && sender.post(loop,[]{}).error==SubmitError::stopped,"scope cleanup ordering");
    cleaned=false;
    scope=std::make_unique<TaskScope>([&]{cleaned=true;too_early=inside;});
    (void)scope->run([&]{inside=true;scope.reset();inside=false;});
    check(cleaned && !too_early,"synchronous self retirement");
    using Feed=QueryStream<int,int,int>;
    auto stream=std::make_unique<Feed>([](int,int source){return std::optional<int>(source);});
    std::optional<Feed::Subscription> self;
    int calls=0;
    self.emplace(std::move(*stream->subscribe(loop,0,[&](auto){++calls;self.reset();})));
    (void)stream->publish(1);(void)stream->publish(2);
    loop.poll({8,1s});
    check(!self && calls==1,"unsubscribed handler ran twice");
    auto listener=stream->subscribe(loop,0,[&](auto){++calls;stream.reset();});
    (void)stream->publish(3); (void)stream->publish(4);
    loop.poll({8,1s});
    check(!stream && calls==2 && listener->stats().closed && !listener->queries().send(0),"producer release in delivery");
    stream=std::make_unique<Feed>([&](int,int source){stream.reset();return std::optional<int>(source);});
    auto projected=stream->subscribe(loop,0,[&](auto){++calls;});
    (void)stream->publish(1);
    loop.poll({8,1s});
    check(!stream && projected->stats().closed && calls==2,"producer release in projection");
}

#if !defined(__EMSCRIPTEN__) || defined(__EMSCRIPTEN_PTHREADS__)
// Last-reference release on a worker must not join that same worker.
// Promise barriers ensure the test never races destruction with submission.
void worker_retirement() {
    using namespace ii::io;
    Runtime workers({.workers=1,.capacity=16});
    std::promise<void> start;
    auto gate=start.get_future().share();
    (void)workers.post([gate]{gate.wait();});
    auto queue=std::make_unique<SerialQueue>(workers);
    auto io=std::make_unique<AsyncIO>(workers,Channel{});
    auto session=workers.create_session();
    bool extra=false;
    (void)queue->post([&]{queue.reset();});
    (void)queue->post([&]{extra=true;});
    (void)io->queries().post(Flush{},[&](auto){io.reset();});
    (void)session->post(workers,[&]{session.reset();});
    start.set_value();
    check(workers.wait_idle() && !queue && !io && !session && !extra,"worker-side release");
    EventLoop loop;
    Thread worker;
    (void)loop.post([]{throw 51;});
    (void)loop.post([&]{loop.request_stop();});
    check(worker.start(loop) && worker.join() && loop.failure_count()==1,"managed loop survived exception");
    std::promise<void> allow,finished;
    auto begin=allow.get_future().share();
    auto exit=finished.get_future();
    auto thread=std::make_unique<Thread>();
    check(bool(thread->start([&](ThreadContext&) {
        begin.wait();
        thread.reset();
        finished.set_value_at_thread_exit();
    })),"self-retiring thread startup");
    allow.set_value();
    check(exit.wait_for(3s)==std::future_status::ready && !thread,"worker thread self retirement");

    std::promise<void> release_runtime,runtime_done;
    auto start_runtime=release_runtime.get_future().share();
    auto end_runtime=runtime_done.get_future();
    auto pool=std::make_unique<Runtime>(RuntimeOptions{.workers=1,.capacity=4});
    auto survivor=pool->create_session();
    auto final=pool->post([&] {
        start_runtime.wait();
        pool.reset();
        runtime_done.set_value_at_thread_exit();
    });
    check(bool(final),"runtime self-retiring submission");
    release_runtime.set_value();
    check(end_runtime.wait_for(3s)==std::future_status::ready && !pool &&
          !final.token.pending() && survivor->closed(),"runtime worker cleanup and session retirement");
    auto chunks=std::make_unique<ChunkQueue>();
    std::promise<void> release;
    auto ready=release.get_future().share();
    auto ticket=chunks->submit({.items=4,.chunk_items=1,.cpu=[&](ChunkRange,std::stop_token) {
        ready.wait(); chunks.reset(); return ii::core::Result<void>{};
    }});
    release.set_value();
    auto state=ticket->snapshot();
    const auto until=Clock::now()+3s;
    while (state.phase!=ChunkPhase::cancelled && Clock::now()<until)
        state=ticket->wait_for_change(state.revision,100ms);
    check(state.phase==ChunkPhase::cancelled && !chunks,"chunk retirement failed");
}
#endif
}

int main() {
    try {
        auto abandoned=EventLoop::Sender{};
        {
            EventLoop errors(1);
            abandoned=errors.sender();
            const auto cause=std::make_exception_ptr(std::runtime_error("native event"));
            check(!abandoned.report_failure({}) && abandoned.report_failure(cause),"native diagnostic not recorded");
            check(errors.failure_count()==1 && errors.take_failure()==cause,"native diagnostic not recoverable");
        }
        check(!abandoned.report_failure(std::make_exception_ptr(1)),"expired host retained the event loop");
        independent_events();
        independent_io();
        repeated_and_hosted();
        callback_retirement();
        throwing_admission();
        frame_retirement();
#if !defined(__EMSCRIPTEN__) || defined(__EMSCRIPTEN_PTHREADS__)
        if (Thread::supported()) worker_retirement();
#endif
    } catch (const std::exception& error) {
        std::cerr<<error.what()<<'\n'; return 1;
    } catch (...) {
        std::cerr<<"individual event escaped the pump\n"; return 1;
    }
}
