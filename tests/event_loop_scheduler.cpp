#include "file_fixture.h"
#include <iiSDKCore/Runtime/EventLoop.h>
#include <iiSDKCore/Runtime/FrameLoop.h>
#include <iiSDKCore/Runtime/HostLoop.h>
#include <iiSDKCore/IO/NativePipe.h>
#include <array>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace ii::runtime::scheduler_test {
// Per-thread measurements exclude other loops, monitor activity and fixtures.
thread_local std::size_t acquisitions=0, locks_held=0, clock_samples=0;
thread_local Task after_probe, before_retry;
thread_local bool reject_monitor=false, reject_storage=false;
void before_reserve() {
    if (std::exchange(reject_storage,false)) throw std::bad_alloc{};
}
bool reject_monitor_start() noexcept { return std::exchange(reject_monitor,false); }
#if defined(__EMSCRIPTEN__)
thread_local bool force_would_block=false;
#endif

void mutex_acquired() noexcept { ++acquisitions; ++locks_held; }
void mutex_released() noexcept { --locks_held; }
void clock_sampled() noexcept { ++clock_samples; }

// Consume the hook once so a new probe or retry sees the real scheduler path.
void invoke(Task& hook) {
    Task owned;
    owned.swap(hook);
    if (!owned) return;
    if (locks_held) throw std::runtime_error("I/O hook ran under the scheduler mutex");
    owned();
}
void after_io_probe() { invoke(after_probe); }
void before_io_retry() { invoke(before_retry); }
#if defined(__EMSCRIPTEN__)
// Virtual files are always ready. Simulate a transient result after a real
// transfer so this build exercises the same retry admission as native pipes.
void after_io_transfer(io::IOResult& result) {
    if (!std::exchange(force_would_block,false)) return;
    if (locks_held || !result) throw std::runtime_error("expected a completed virtual file transfer outside the lock");
    result=std::unexpected(io::Error{io::ErrorCode::would_block,{}});
}
#endif
}

namespace {
using namespace ii::runtime;
using namespace std::chrono_literals;
namespace hook=ii::runtime::scheduler_test;

void check(bool result,const char* reason) {
    if (!result) throw std::runtime_error(reason);
}

void frame_state() {
    constexpr std::size_t ticks=64;
    EventLoop events;
    FrameLoop frames(events);
    std::size_t called=0;
    for (std::size_t index=0;index<ticks;++index)
        check(bool(frames.add([&](const FrameContext&){++called;})),"register each tick");
    const auto before=hook::acquisitions;
    const auto report=frames.step(Clock::time_point(1s));
    const auto frame_locks=hook::acquisitions-before;
    check(report.callbacks==ticks && called==ticks,"frame ran every registered tick");
    check(events.stats().pending==0 && hook::acquisitions-before==frame_locks+1,
          "control query must acquire the measured mutex once");
    if (frame_locks)
        throw std::runtime_error("state acquired the EventLoop mutex "+std::to_string(frame_locks)+
                                 " times during "+std::to_string(ticks)+" ticks");
}

struct DispatchCounts final { std::size_t locks, clock_reads; };

// Measure only poll, and use a callback-limited pump so the last callback
// cannot be followed by an extra attempt to select work.
DispatchCounts measure_dispatch(std::size_t count) {
    EventLoop loop(count);
    std::size_t called=0;
    for (std::size_t index=0;index<count;++index)
        check(bool(loop.post([&]{++called;})),"enqueue ordinary callback");
    const auto locks=hook::acquisitions;
    const auto clocks=hook::clock_samples;
    check(loop.poll({count,1h})==count && called==count,"dispatch runs the full callback budget");
    const DispatchCounts result{hook::acquisitions-locks,hook::clock_samples-clocks};
    check(loop.stats().pending==0,"each callback's slot was released");
    return result;
}

void dispatch() {
    constexpr std::size_t count=64;
    const auto one=measure_dispatch(1);
    const auto many=measure_dispatch(count);
    check(many.locks==one.locks+count-1,"each additional callback uses one scheduler critical section");
    if (many.clock_reads!=count || one.clock_reads!=1)
        throw std::runtime_error("dispatch sampled the clock "+std::to_string(many.clock_reads)+
                                 " times for "+std::to_string(count)+" callbacks");
}

// Count lock acquisitions during the stop call only. Each queued capture
// must retire outside the measured mutex and every token must be retired.
std::size_t measure_stop(std::size_t count) {
    EventLoop loop(512);
    std::vector<TaskToken> tokens;
    std::size_t retired=0, invoked=0;
    bool unlocked=true;
    for (std::size_t index=0;index<count;++index) {
        auto lifetime=std::shared_ptr<int>(new int,[&](int* memory) {
            delete memory;
            unlocked &= hook::locks_held==0;
            ++retired;
        });
        const auto posted=loop.after(1h,[lifetime,&invoked]{ ++invoked; });
        check(bool(posted),"queue a timer for bulk stop");
        tokens.push_back(posted.token);
    }
    loop.suspend();
    const auto before=hook::acquisitions;
    loop.request_stop();
    const auto locks=hook::acquisitions-before;
    check(loop.state()==LoopState::stopped && unlocked && retired==count && invoked==0,
          "shutdown retires queued captures outside the scheduler mutex");
    const auto stats=loop.stats();
    check(stats.pending==0 && stats.cancelled==count,"stop accounts for every queued slot");
    for (const auto& token:tokens)
        check(!token.pending() && token.wait() && !token.cancel(),"shutdown leaves no live queued token");
    return locks;
}

void stop_locks() {
    check(measure_stop(0)==1,"an empty stop acquires the scheduler mutex once");
    const auto one=measure_stop(1);
    const auto many=measure_stop(256);
    if (one!=2 || many!=2)
        throw std::runtime_error("stop acquired the scheduler mutex "+std::to_string(one)+
            " times for one and "+std::to_string(many)+" times for 256 queued tasks");
}

void stop_retirement() {
    EventLoop loop(3);
    const auto timer=loop.on_signal([]{});
    check(bool(timer),"queue an unsignaled callback");
    TaskToken watched;
    bool reentered=false;
    auto capture=std::shared_ptr<int>(new int,[&](int* memory) {
        delete memory;
        // Slots stay reserved during capture destruction. This callback
        // owns the retirement barrier and cannot wait for its own batch.
        reentered=watched.pending() && !watched.wait() && timer.token.pending() && !timer.token.wait();
        loop.request_stop();
    });
    const auto io=loop.watch(ii::io::Channel{},ii::io::Interest::readable,
                             [capture](ii::io::Result<void>){});
    check(bool(io),"queue a captured watch");
    watched=io.token;
    capture.reset();
    loop.request_stop();
    check(reentered && watched.wait() && timer.token.wait() && loop.stats().pending==0,
          "queued watches and signaled tasks retire together without reentrant waits");
}

using namespace ii::io;

#if !defined(__EMSCRIPTEN__)
// A native nonblocking reader can lose readiness after another callback reads
// the byte. Keep its writer open throughout the readiness test.
struct Pipe final {
    Channel reader;
#if defined(_WIN32)
    struct Handle final {
        HANDLE value=INVALID_HANDLE_VALUE;
        ~Handle() { if (value!=INVALID_HANDLE_VALUE) CloseHandle(value); }
    } writer;
    Pipe() {
        const auto name=L"\\\\.\\pipe\\iiSDKCore-scheduler-"+std::to_wstring(GetCurrentProcessId());
        Handle server{CreateNamedPipeW(name.c_str(),PIPE_ACCESS_INBOUND | FILE_FLAG_FIRST_PIPE_INSTANCE,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_NOWAIT | PIPE_REJECT_REMOTE_CLIENTS,
            1,4096,4096,0,nullptr)};
        check(server.value!=INVALID_HANDLE_VALUE,"create named pipe fixture");
        writer.value=CreateFileW(name.c_str(),GENERIC_WRITE,0,nullptr,OPEN_EXISTING,0,nullptr);
        check(writer.value!=INVALID_HANDLE_VALUE,"open named pipe writer");
        check(ConnectNamedPipe(server.value,nullptr) || GetLastError()==ERROR_PIPE_CONNECTED,
              "connect named pipe endpoints");
        auto read=NativePipe::adopt(reinterpret_cast<std::intptr_t>(std::exchange(server.value,INVALID_HANDLE_VALUE)),Access::read);
        check(bool(read),"adopt named pipe reader");
        reader=std::move(*read);
    }
    void send() {
        DWORD written=0;
        check(WriteFile(writer.value,"x",1,&written,nullptr) && written==1,"make the pipe readable");
    }
#else
    Channel writer;
    Pipe() {
        int handles[2];
        check(::pipe(handles)==0,"create readiness fixture");
        auto read=NativePipe::adopt(handles[0],Access::read);
        auto write=NativePipe::adopt(handles[1],Access::write);
        check(read.has_value() && write.has_value(),"adopt pipe endpoints");
        reader=std::move(*read);
        writer=std::move(*write);
    }
    void send() {
        const std::array data{std::byte{42}};
        check(writer.write(data)==1,"make the pipe readable");
    }
#endif
    void consume() {
        std::array<std::byte,1> data{};
        const auto reply=reader.read(data);
        check(reply && reply->bytes==1,"consume the sampled byte");
    }
};
#else
// Node and browser tests use the target's virtual filesystem.
Channel virtual_file(const char* name) {
    auto file=ii::testing::open_file(name,{Access::read_write,Creation::truncate});
    check(bool(file),"create a virtual file for I/O probing");
    const std::array data{std::byte{42}};
    check(file->write(data)==1 && bool(file->seek(0)),"make the virtual file readable");
    return std::move(*file);
}
#endif

void io_lifecycle() {
    EventLoop loop(1);
#if defined(__EMSCRIPTEN__)
    auto file=virtual_file("scheduler-lifecycle");
    unsigned closed=0;
    const auto watch=loop.watch(file,Interest::readable,[&](Result<void> result) {
        check(!result && result.error().code==ErrorCode::closed,"deliver the newly closed virtual file");
        ++closed;
    });
    check(bool(watch),"admit readiness watch");
    hook::after_probe=[&]{
        loop.suspend();
        check(bool(file.close()),"close the virtual file during suspension");
        loop.resume();
    };
    check(loop.poll({1,1s})==0 && watch.token.pending(),"discard the pre-suspension readiness sample");
    check(loop.poll({1,1s})==1 && !watch.token.pending() && closed==1,"resample the virtual file once after resume");
#else
    Pipe pipe;
    pipe.send();
    unsigned ready=0;
    const auto watch=loop.watch(pipe.reader,Interest::readable,[&](Result<void> result) {
        check(bool(result),"deliver current readiness");
        ++ready;
    });
    check(bool(watch),"admit readiness watch");
    hook::after_probe=[&]{
        loop.suspend();
        pipe.consume();
        loop.resume();
    };
    check(loop.poll({1,1s})==0 && watch.token.pending() && ready==0,
          "a probe from before suspension cannot publish after resume");
    pipe.send();
    check(loop.poll({1,1s})==1 && !watch.token.pending() && ready==1,
          "the resumed revision receives fresh readiness once");
#endif
}

// The first failed native monitor launch must not consume capacity, poison
// the host or prevent a subsequent unrelated event from being dispatched.
void storage_failure() {
    EventLoop loop(1);
    hook::reject_storage=true;
    check(loop.post([]{}).error==SubmitError::unavailable,"storage rejection on post");
    hook::reject_storage=true;
    check(loop.watch(Channel{},Interest::readable,[](auto){}).error==SubmitError::unavailable,
          "storage rejection on watch");
    hook::reject_storage=true;
    auto tick=loop.realtime({.period=100ms,.deadline=100ms,.runtime=5ms},[](auto const&){return SliceResult::stop;});
    check(tick.error==SubmitError::unavailable && loop.stats().rejected==3 &&
          loop.stats().pending==0 && loop.post([]{}) && loop.poll()==1,"failed admission released the slot");
}
void monitor_failure() {
    EventLoop loop(1);
    HostLoop host(loop,[]() noexcept {});
    hook::reject_monitor=true;
    auto watch=loop.watch(Channel{},Interest::readable,[](Result<void>){});
    check(watch.error==SubmitError::unavailable && !watch.token.pending() &&
          loop.stats().pending==0 && loop.stats().rejected==1,"monitor launch rejection");
    bool done=false;
    check(bool(loop.post([&]{done=true;})) && loop.poll()==1 && done,"host survived admission failure");
#if !defined(__EMSCRIPTEN__)
    check(bool(loop.watch(Channel{},Interest::readable,[](Result<void>){})) &&
          host.io_waiter_active(),"monitor launch retry");
#endif
}

// A channel may be admitted while an older snapshot is being probed without
// the scheduler lock. Failure of that snapshot cannot complete the new one.
void failed_snapshot() {
    EventLoop loop(3);
    bool failed=false, independent=false, continued=false;
    check(bool(loop.watch(Channel{},Interest::readable,[&](Result<void> result) {
        failed=!result && result.error().code==ErrorCode::system_error;
    })),"seed failing snapshot");
    hook::after_probe=[&] {
        check(bool(loop.watch(Channel{},Interest::readable,[&](Result<void> result) {
            independent=!result && result.error().code==ErrorCode::closed;
        })),"late watch admission");
        throw std::runtime_error("native probe failed");
    };
    check(bool(loop.post([&]{continued=true;})),"ordinary event admission");
    (void)loop.poll({4,1s});
    check(failed && independent && continued && loop.failure_count()==1 &&
          loop.take_failure() && loop.stats().pending==0,"probe failure leaked into a newer I/O operation");
}

void io_admission() {
    failed_snapshot();
    EventLoop loop(2);
#if defined(__EMSCRIPTEN__)
    unsigned delivered=0;
    auto received=[&](Result<void> result) {
        check(!result && result.error().code==ErrorCode::closed,"deliver closed channel completion");
        ++delivered;
    };
    check(bool(loop.watch(Channel{},Interest::readable,received)),"seed the first readiness snapshot");
    hook::after_probe=[&]{
        check(bool(loop.watch(Channel{},Interest::readable,received)),"admit a watch after the snapshot");
    };
    check(loop.poll({2,1s})==2 && delivered==2,"the host pump checks the admitted revision before returning");
#else
    Pipe idle;
    check(bool(loop.watch(idle.reader,Interest::readable,[](Result<void>){},{.polling_interval=10s})),
          "keep an indefinite native wait eligible");
    bool delivered=false;
    auto driver=std::async(std::launch::async,[&] {
        hook::after_probe=[&]{
            check(bool(loop.watch(Channel{},Interest::readable,[&](Result<void> result) {
                delivered=!result && result.error().code==ErrorCode::closed;
                loop.request_stop();
            })),"admit a watch after the snapshot");
        };
        loop.run({4,1s});
    });
    const bool finished=driver.wait_for(2s)==std::future_status::ready;
    if (!finished) loop.request_stop();
    driver.get();
    check(finished && delivered,
          "native driver checks an admitted revision before sleeping without its readiness");
#endif
}

void io_retry() {
    EventLoop loop(2);
#if defined(__EMSCRIPTEN__)
    const auto reader=virtual_file("scheduler-retry");
    constexpr std::size_t attempts=1;
    hook::force_would_block=true;
#else
    Pipe pipe;
    pipe.send();
    check(bool(loop.watch(pipe.reader,Interest::readable,[&](Result<void> result) {
        check(bool(result),"the first watch also observed readiness");
        pipe.consume();
    },{.priority=Priority::high})),"admit the first consumer");
    const auto reader=pipe.reader;
    constexpr std::size_t attempts=2;
#endif
    CancellationSource stop;
    unsigned cancelled=0;
    const auto read=loop.read(reader,Read{Buffer(1),0,1,5s,stop.token()},[&](IOResult result) {
        check(!result && result.error().code==ErrorCode::cancelled,"cancellation won the retry race");
        ++cancelled;
    });
    check(bool(read),"admit a read that will lose the readiness race");
    hook::before_retry=[&]{ check(stop.cancel(),"cancel after would_block and before retry admission"); };
    check(loop.poll({2,1s})==attempts && cancelled==1 && !read.token.pending(),
          "a cancelled transfer completes in the current pump without requeueing");
    check(loop.poll({2,1s})==0 && cancelled==1,"cancelled read completes only once");
}

#if !defined(__EMSCRIPTEN__) || defined(__EMSCRIPTEN_PTHREADS__)
void stop_io() {
    EventLoop loop(2);
    auto capture=std::make_shared<int>(0);
    const std::weak_ptr<int> lifetime=capture;
    const auto watch=loop.watch(Channel{},Interest::readable,[capture](Result<void>){ ++*capture; });
    check(bool(watch),"queue a watch for stop during probing");
    capture.reset();

    std::promise<void> entered, release;
    const auto may_apply=release.get_future();
    auto driver=std::async(std::launch::async,[&] {
        hook::after_probe=[&]{ entered.set_value(); may_apply.wait(); };
        return loop.poll({2,1s});
    });
    const bool probing=entered.get_future().wait_for(2s)==std::future_status::ready;
    bool saw_stop=false, capture_alive=false;
    std::future<void> stopping;
    try {
        if (probing) {
            stopping=std::async(std::launch::async,[&]{loop.request_stop();});
            const auto deadline=Clock::now()+2s;
            while (loop.state()!=LoopState::stopped && Clock::now()<deadline) std::this_thread::yield();
            saw_stop=loop.state()==LoopState::stopped;
            capture_alive=stopping.wait_for(25ms)==std::future_status::timeout && !lifetime.expired();
        }
    } catch (...) {
        release.set_value();
        throw;
    }
    release.set_value();
    const auto executed=driver.get();
    if (stopping.valid()) stopping.get();
    check(probing && saw_stop && capture_alive && executed==0 && !watch.token.pending() && lifetime.expired(),
          "stop retains the probe's slot and captures until the batch can retire");
}
#endif
}

int main(int argc,char** argv) {
    try {
        const std::string_view test=argc==2 ? argv[1] : "";
        if (test=="frame-state") frame_state();
        else if (test=="dispatch") dispatch();
        else if (test=="stop-locks") stop_locks();
        else if (test=="stop-retirement") stop_retirement();
        else if (test=="io-lifecycle") io_lifecycle();
        else if (test=="io-admission") io_admission();
        else if (test=="io-retry") io_retry();
        else if (test=="monitor-failure") monitor_failure();
        else if (test=="storage-failure") storage_failure();
#if !defined(__EMSCRIPTEN__) || defined(__EMSCRIPTEN_PTHREADS__)
        else if (test=="stop-io") stop_io();
#endif
        else throw std::invalid_argument("unknown scheduler test case");
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
