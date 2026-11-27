#include <iiSDKCore/Runtime/ChunkQueue.h>
#include <iiSDKCore/Runtime/ChunkQueueC.h>
#include <iiSDKCore/Runtime/ResourceControlC.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <vector>

using namespace ii::runtime;
using namespace std::chrono_literals;
namespace {
void check(bool v,const char* m) { if(!v) throw std::runtime_error(m); }
#if defined(__EMSCRIPTEN__) && !defined(__EMSCRIPTEN_PTHREADS__)
// A queue requires a real worker, including when all lanes are devices.
void unavailable_workers() {
    bool unsupported=false;
    try { ChunkQueue queue; }
    catch(const std::system_error& error) {
        unsupported=error.code()==std::errc::operation_not_supported;
    }
    check(unsupported,"single-threaded WASM must report unsupported workers before starting lanes");
    iisdkcore_chunk_queue* queue=nullptr;
    const iisdkcore_chunk_lane lane{1,1};
    check(iisdkcore_chunk_queue_create(0,1,&lane,1,&queue)==IISDKCORE_RESOURCE_UNSUPPORTED && !queue,
          "the C queue must report unsupported workers without publishing a handle");
}
#else
template<class T> T take(ii::core::Result<T> value) { if(!value) throw std::runtime_error(value.error().message); return std::move(*value); }
struct Gate {
    std::mutex mutex;
    std::condition_variable cv;
    bool entered=false, open=false;
    void wait() { std::unique_lock lock(mutex); entered=true; cv.notify_all(); cv.wait(lock,[&]{return open;}); }
    void await() { std::unique_lock lock(mutex); check(cv.wait_for(lock,3s,[&]{return entered;}),"external completion was not reached"); }
    void release() { {std::lock_guard lock(mutex);open=true;} cv.notify_all(); }
};
ChunkSnapshot phase(ChunkTicket& task,ChunkPhase wanted) {
    auto state=task.snapshot();
    const auto end=std::chrono::steady_clock::now()+3s;
    while(state.phase!=wanted && std::chrono::steady_clock::now()<end)
        state=task.wait_for_change(state.revision,100ms);
    check(state.phase==wanted,"task phase was not reached"); return state;
}
void producers() {
    ChunkQueue queue({.cpu_workers=3,.capacity=32});
    std::atomic<int> count=0;
    std::mutex mutex;
    std::vector<ChunkTicket> tasks;
    std::vector<std::thread> producers;
    for(int p=0;p<4;++p) producers.emplace_back([&] {
        for(int i=0;i<6;++i) {
            ChunkWork w; w.items=23; w.chunk_items=4;
            w.cpu=[&](ChunkRange r,std::stop_token) -> ii::core::Result<void> { count+=r.count; return {}; };
            auto task=take(queue.submit(std::move(w)));
            std::lock_guard lock(mutex);tasks.push_back(std::move(task));
        }
    });
    for(auto& t:producers)t.join();
    for(auto& task:tasks)check(phase(task,ChunkPhase::completed).completed_items==23,"CPU chunks lost work");
    check(count==4*6*23,"multiple producers or CPU chunks were lost");
    check(bool(queue.close()),"CPU queue did not close");
}
void one_task_wakes_multiple_lanes() {
    auto gate=std::make_shared<Gate>();
    std::condition_variable claimed;
    std::mutex mutex;
    unsigned cpu=0,device=0;
    ChunkQueue queue({.cpu_workers=2,.capacity=1,.devices={{.group_size=1,.max_groups=1}}});
    ChunkWork work;
    work.items=4;work.chunk_items=1;
    work.cpu=[&](ChunkRange,std::stop_token)->ii::core::Result<void> {
        {std::lock_guard lock(mutex);++cpu;claimed.notify_one();}
        gate->wait();return {};
    };
    work.device=[&](std::size_t,ChunkDispatch,std::stop_token)->ii::core::Result<ChunkSubmission> {
        {std::lock_guard lock(mutex);++device;claimed.notify_one();}
        return ChunkSubmission{.wait=[gate]()->ii::core::Result<void>{gate->wait();return {};}};
    };
    auto task=take(queue.submit(work));
    bool concurrent;
    {std::unique_lock lock(mutex);concurrent=claimed.wait_for(lock,3s,[&]{return cpu==2 && device==1;});}
    const auto paused=task.pause();
    gate->release();
    check(concurrent && paused,"one admission activates all matching CPU and device lanes");
    check(phase(task,ChunkPhase::paused).claimed_items==3,"pause unlinks the remaining work on both lanes");
    check(bool(task.resume()) && phase(task,ChunkPhase::completed).completed_items==4,"resume makes the remainder runnable");
    auto next=take(queue.submit(work));
    check(!task.resume() && phase(next,ChunkPhase::completed).completed_items==4,
          "a retired ticket cannot modify the entry of its reused slot");
}
void device_limits_allow_parallel_claims() {
    auto gate=std::make_shared<Gate>();
    std::condition_variable claimed;
    std::mutex mutex;
    std::size_t active=0;
    ChunkQueue queue({.cpu_workers=0,.capacity=1,
                      .devices={{.group_size=4,.max_groups=1},{.group_size=2,.max_groups=1},
                                {.group_size=1,.max_groups=1}}});
    ChunkWork work;
    work.items=8;work.chunk_items=8;
    work.device=[&](std::size_t,ChunkDispatch,std::stop_token)->ii::core::Result<ChunkSubmission> {
        {std::lock_guard lock(mutex);++active;claimed.notify_one();}
        return ChunkSubmission{.wait=[gate]()->ii::core::Result<void>{gate->wait();return {};}};
    };
    auto task=take(queue.submit(std::move(work)));
    bool concurrent;
    {std::unique_lock lock(mutex);concurrent=claimed.wait_for(lock,3s,[&]{return active==3;});}
    gate->release();
    check(concurrent,"device limits can split one configured chunk among multiple lanes");
    check(phase(task,ChunkPhase::completed).completed_items==8,"all device splits complete exactly once");
}
void gpu_control() {
    ChunkQueue queue({.cpu_workers=0,.capacity=4,.devices={{.group_size=4,.max_groups=2}}});
    auto gate=std::make_shared<Gate>();
    std::mutex geometry_mutex;
    std::vector<ChunkDispatch> geometry;
    std::atomic<int> collects=0,signals=0;
    ChunkWork w; w.items=14;w.chunk_items=10;
    w.device=[&](std::size_t index,ChunkDispatch d,std::stop_token) -> ii::core::Result<ChunkSubmission> {
        check(index==0,"wrong device lane");
        {std::lock_guard lock(geometry_mutex);geometry.push_back(d);}
        return ChunkSubmission{.wait=[gate]()->ii::core::Result<void>{gate->wait();return {};},
            .collect=[&]()->ii::core::Result<void>{++collects;return {};}};
    };
    w.interrupt=[&](std::uint64_t type,std::span<const std::byte> data)->ii::core::Result<void> {
        check(type==123 && data.size()==1,"custom interrupt changed");++signals;return {};
    };
    auto task=take(queue.submit(std::move(w)));gate->await();
    auto live=task.snapshot();
    check(live.device_submitted==1 && live.device_active==1 && live.completed_items==0,"submitted work was reported complete early");
    const std::byte data[]{std::byte{42}};
    check(bool(task.interrupt(123,data)) && signals==1,"custom interrupt was not delivered");
    check(bool(task.pause()),"pause rejected");
    check(task.snapshot().phase==ChunkPhase::pausing,"active device work did not enter pausing");
    gate->release();phase(task,ChunkPhase::paused);
    check(bool(task.resume()),"resume rejected");
    auto complete=phase(task,ChunkPhase::completed);
    check(complete.completed_items==14 && complete.device_submitted==2 && collects==2,"device work completion incorrect");
    check(geometry.size()==2 && geometry[0].range.offset==0 && geometry[0].range.count==8 &&
          geometry[0].groups==2 && geometry[1].range.offset==8 && geometry[1].range.count==6 &&
          geometry[1].groups==2,"device geometry ignored logical limits");
    check(!task.interrupt(123,data),"terminal task accepted an interrupt");
    check(bool(queue.close()),"device queue did not close");
}
void cancel_submitted() {
    ChunkQueue queue({.cpu_workers=0,.capacity=1,.devices={{.group_size=4,.max_groups=2}}});
    auto gate=std::make_shared<Gate>(); std::atomic<int> collects=0;
    ChunkWork work;work.items=32;work.chunk_items=8;
    work.device=[&](std::size_t,ChunkDispatch,std::stop_token)->ii::core::Result<ChunkSubmission>{
        return ChunkSubmission{.wait=[gate]()->ii::core::Result<void>{gate->wait();return {};},
                               .collect=[&]()->ii::core::Result<void>{++collects;return {};}};
    };
    auto task=take(queue.submit(work));gate->await();
    auto rejected=queue.submit(work);check(!rejected && rejected.error().code==ii::core::ErrorCode::full,"queue capacity ignored");
    check(bool(task.cancel()) && task.snapshot().phase==ChunkPhase::cancelling,"cancellation was reported complete early");
    gate->release();auto state=phase(task,ChunkPhase::cancelled);
    check(state.device_submitted==1 && state.completed_items==0 && collects==0,"cancelled device work was reclaimed or collected early");
    check(bool(queue.close()),"cancelled queue did not close");
}
void collection_and_close() {
    ChunkQueue queue({.cpu_workers=0,.capacity=1,.devices={{.group_size=4,.max_groups=2}}});
    auto gate=std::make_shared<Gate>();
    ChunkWork work;work.items=8;work.chunk_items=8;
    work.device=[gate](std::size_t,ChunkDispatch,std::stop_token)->ii::core::Result<ChunkSubmission> {
        return ChunkSubmission{.wait=[]()->ii::core::Result<void>{return {};},
                               .collect=[gate]()->ii::core::Result<void>{gate->wait();return {};}};
    };
    auto task=take(queue.submit(std::move(work)));gate->await();
    auto state=task.snapshot();
    if(state.device_active!=1 || state.device_in_flight!=0 || state.completed_items!=0) {
        gate->release();throw std::runtime_error("GPU completion and host collection were conflated");
    }
    std::atomic<bool> closed=false;
    std::thread closer([&]{closed=bool(queue.close());});
    try {
        phase(task,ChunkPhase::cancelling);
        check(!closed,"queue closed while host collection was active");
    } catch(...) {gate->release();closer.join();throw;}
    gate->release();closer.join();
    check(closed && task.snapshot().phase==ChunkPhase::cancelled,"queue did not retire active collection");
}
void cpu_cooperative_cancel() {
    ChunkQueue queue({.cpu_workers=1,.capacity=1});
    std::mutex mutex;std::condition_variable changed;bool entered=false;
    std::atomic<bool> observed=false;
    ChunkWork work;work.items=12;work.chunk_items=2;
    work.cpu=[&](ChunkRange,std::stop_token stop)->ii::core::Result<void> {
        std::unique_lock lock(mutex);
        std::stop_callback notify(stop,[&]{changed.notify_all();});
        entered=true;changed.notify_all();
        if(!changed.wait_for(lock,3s,[&]{return stop.stop_requested();}))
            return ii::core::fail(ii::core::ErrorCode::failed,"CPU stop was not delivered");
        observed=true;return ii::core::fail(ii::core::ErrorCode::cancelled,"cooperative stop");
    };
    auto task=take(queue.submit(std::move(work)));
    {std::unique_lock lock(mutex);check(changed.wait_for(lock,3s,[&]{return entered;}),"CPU callback did not start");}
    check(bool(task.cancel()),"CPU cancellation rejected");
    const auto result=phase(task,ChunkPhase::cancelled);
    check(observed && result.claimed_items==2 && result.completed_items==0,"CPU stop or unscheduled-work cancellation failed");
    check(bool(queue.close()),"CPU cancellation did not close");
}
#endif
}
int main() {
    try {
#if defined(__EMSCRIPTEN__) && !defined(__EMSCRIPTEN_PTHREADS__)
        unavailable_workers();
        std::cout<<"chunk queue rejects workerless WASM\n";
#else
        producers();
        one_task_wakes_multiple_lanes();
        device_limits_allow_parallel_claims();
        gpu_control();
        cancel_submitted();
        collection_and_close();
        cpu_cooperative_cancel();
        std::cout<<"chunk queue tests passed\n";
#endif
    } catch(const std::exception& e) {std::cerr<<e.what()<<'\n';return 1;}
}
