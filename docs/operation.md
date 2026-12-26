# Tracked asynchronous work (0.14.0)

## 기능 요청과 의존성 준비

앱은 사용자의 동작을 등록된 기능 ID로 변환하고 `ii::runtime::request_feature`에 전달한다.
`iiSDKCore::Runtime`을 연결하고 `#include <iiSDKCore>` 또는
`#include <iiSDKCore/Runtime/FeatureRequest.h>`를 사용한다.
기능별로 필요한 의존성 ID와 실행 함수를 등록한다. 의존성별로 선행 ID, 검사 함수와
필요한 경우 빌드 함수를 등록한다. 플랫폼, 버전, 권한, 모델이나 도구의 실제 사용 가능
여부를 판단하는 기준은 앱이 제공한다. Core는 입력 문장을 명령으로 해석하지 않는다.

- `FeatureMode::inspect`는 선택한 기능의 전이 의존성을 검사한다. 준비 상태는
  `ready`, 빌드가 필요한 경우는 `needs_build`, 자동 준비가 불가능한 경우는 `blocked`이다.
- `FeatureMode::prepare`는 필요한 항목만 빌드하고 검증한다. 앱의 실행 함수는 호출하지 않는다.
- 기본값 `FeatureMode::execute`는 동일한 준비 과정을 거친 뒤 등록된 실행 함수를 한 번 호출한다.
  완료 상태는 `executed`이다. 실행 함수가 큐에 요청을 넣는 역할이라면 이 상태는 큐에 넣기까지의 성공을 의미한다.

### 실행 계약

1. `FeatureCatalog`에서 요청한 기능과 그 선행 관계만 찾는다. 알 수 없는 ID, 순환,
   검사 함수 누락, 실행 모드의 실행 함수 누락은 콜백을 호출하기 전에 `core::Result` 오류로 반환한다.
2. `DependencyGraph` 순서로 각 항목을 검사한다. `available`은 그대로 사용한다.
   `missing`과 `incompatible`만 빌드 후보이다. `blocked` 또는 준비가 필요한데 빌드 함수가
   없는 항목이 있으면 다른 항목도 빌드하지 않는다. 검사 자체의 오류는 `probe_failed`이다.
3. 같은 요청 안에서 공통 의존성을 한 번만 빌드한다. 앞선 빌드가 뒤의 항목을
   충족했는지 검사하고 이미 준비되었으면 건너뛴다. 빌드 성공 직후 해당 항목을 재검사한다.
   하나라도 빌드했다면 마지막에 전체를 재검증한다.
4. `build_failed`, `verification_failed`, `execution_failed`, `cancelled`는 각각
   빌드 오류, 준비 상태 미충족, 기능 실행 오류, 협력적 취소를 나타낸다.
   `FeatureReport`의 `subject`와 `error`에서 실패 대상과 원인을 찾는다.
   `dependencies`는 검사 순서대로 최초 판정 `before`, 최근 판정 `current`, 빌드 함수 등록 여부
   `buildable`, 실행 시도 여부 `build_attempted`를 보존한다. 중단된 요청은 확인한 범위까지만 보고한다.
   이전에 만든 산출물을 자동 삭제하거나 실패한 빌드를 반복하지 않는다.

### 앱 연결 예시

다음 예시에서 `probe_encoder`는 인코더 실행 가능 여부와 필요한 코덱을 확인하는 앱 함수이다.
`build_encoder`는 앱이 승인한 절대 실행 경로와 인수를 담은 `ii::process::Launch`이고,
`start_video`는 해당 요청에 필요한 설정을 보유한 실행 함수이다.

```cpp
using namespace ii::runtime;
FeatureCatalog catalog;
catalog.dependencies["encoder"] = {
    {}, probe_encoder, process_dependency_builder(build_encoder, deadline)
};
catalog.features["video"] = {{"encoder"}, start_video};
auto result = request_feature(catalog, {"video", FeatureMode::execute, stop});
```

- 앱은 카탈로그와 콜백이 사용하는 자원을 호출이 끝날 때까지 유효하게 유지한다.
  검사는 여러 번 호출될 수 있으므로 읽기 전용으로 구현한다. 빌드 함수는 결과물 게시를 끝낸 뒤 반환한다.
- 호출은 현재 실행 영역에서 동기적으로 진행한다. 긴 작업은 앱의 워커로 보내고,
  같은 산출물을 갱신하는 요청은 같은 `SerialQueue` 등으로 직렬화한다.
  자동 중복 제거 범위는 요청 하나이다. 서로 다른 프로세스의 동시 빌드는 소유자가 조정한다.
- `process_dependency_builder`는 앱이 지정한 실행 파일을 인수 배열로 실행하고,
  종료 상태와 최대 4096바이트의 표준 오류를 확인한다. 절대 마감 시각은 작업마다 새로 설정한다.
  런타임에 외부 프로세스를 쓸 수 없는 환경은 앱이 제공한 다른 준비 함수 또는 차단 판정을 사용한다.
  제품별 설치, 네트워크 접근, 권한 부여, 업데이트 정책은 호스트가 관리한다.
- 실행 함수는 진행 중에 취소된 경우 실제 부수 효과와 일치하는 결과를 반환한다.
  `std::stop_token`은 실행 중인 임의의 콜백을 강제로 종료하지 않는다.

### C 및 Python 연결

C 호출자는 `Runtime/FeatureRequestC.h`의 `iisdkcore_request_feature`에 선택한 기능을 첫 노드로,
의존성을 후속 노드로 전달한다. 콜백의 문자열과 노드 배열은 빌린 값이다. 최종 상태와 진단은
마지막 방문 콜백에서 복사한다. 함수 반환값 0은 보고서를 전달했다는 뜻이다.

공유 라이브러리 설치본의 `share/iiSDKCore/python`에서 `iisdkcore_features`를 가져온다.
검사 함수는 상태 이름과 설명을 반환하고, 빌드 함수와 실행 함수는 성공 시 `None`을 반환한다.
실패 시 예외를 발생시킨다. 잘못된 요청은 `ValueError`, 정상적으로 처리된 요청의 실제 결과는
`FeatureReport.status`로 구분한다.

```python
from iisdkcore_features import Feature, Dependency, request_feature

features = {"video": Feature(("encoder",), start_video)}
dependencies = {"encoder": Dependency(probe_encoder, build_encoder)}
report = request_feature(core_library_path, features, dependencies, "video",
                         mode="execute", cancelled=cancelled)
```

C++과 Python은 같은 Core 그래프와 준비 절차를 사용한다. `iiSDKCore.FeatureRequest`와
`iiSDKCore.FeatureRequestPython` 자동 시험에서 검사, 준비, 실행, 실패 및 중복 빌드 방지를 검증한다.

## 0.20의 두 단계 소유자 종료

OperationOwner.request_close()는 소유자 stop을 요청하고 대기 작업을 취소하되 활성 작업을
기다리지 않는다. close()가 최종 실행·캡처 장벽이다. ComputeRouter는 모든 실행 자원에
중단을 먼저 전달한 뒤 기다리기 위해 두 단계를 조합한다. 기존 Operation 상태·오류·
부수 효과 의미는 유지한다. 실제 자식 프로세스 연결은 [컴퓨팅 라우터](compute-router.md)를
따르며 tests/compute_router.cpp에서 소유자 종료와 자식 정리를 검사한다.

`Runtime/Operation.h` composes existing executors and TaskScope. It does not change
QueryPort admission, cancellation or receiver-domain completion semantics. Use
typed domain requests/responses and QueryPort for object communication. Use an
Operation when a caller must retain a result even if queued work is removed.
The first production consumer is iiCSMIDI's owned-buffer asynchronous decoder.

```cpp
ii::runtime::Runtime runtime({.workers=1});
ii::runtime::SerialQueue replies(runtime);
ii::runtime::TaskScope receiver;
ii::runtime::OperationOwner owner;
auto task = owner.submit<int>(runtime,
    [](ii::runtime::WorkContext& context) -> ii::core::Result<int> {
        if (auto ready = context.checkpoint(); !ready)
            return std::unexpected(ready.error());
        return 42;
    });
task.then(replies, receiver.sender(), [](auto result) {
    // Runs in replies' serial domain, and only while receiver remains open.
    if (result->value) { /* use the immutable owned result */ }
});
// owner closes before receiver/replies/runtime are destroyed (reverse order).
```

Work returns `core::Result<T>`; T is a concrete non-void type, with
`std::monostate` available for commands with no data. Admission is immediately
observable as SubmitError. Queued/running states have no result. Terminal results
are immutable shared snapshots; one outcome and at most one observer are
published. Snapshot storage is caller-owned and retained independently of the
owner/executor. Executors bound admission and work capacity; callers bound the
number of retained handles/results. No process-wide operation registry exists.

- Situation: Executor refuses admission; Result: `rejected`, original `admission()` error; work never starts
- Situation: Work returns value; Result: `succeeded`, owned value
- Situation: Work returns error / throws; Result: `failed`, original Error / exception_ptr
- Situation: Explicit cancellation before execution; Result: `cancelled`, captures retired, no work invoked
- Situation: Deadline expired before execution; Result: `timed_out`, no work invoked
- Situation: Owner closes/removes pending work; Result: `owner_removed`, captures retired before close returns
- Situation: Executor removes pending work; Result: `executor_stopped`, result retained
- Situation: Running work returns interrupted checkpoint; Result: `owner_removed`, `timed_out` or `cancelled`

`cancel()` requests stop, tries native executor queue cancellation and returns
whether it made a new request. Running C++ callbacks are not preempted. Checkpoints
combine the owner's std::stop_token, the operation's std::stop_token and the
monotonic Deadline. During overlapping interruptions owner removal precedes
deadline, which precedes explicit cancellation. External APIs can bridge either
stop token through `std::stop_callback`; their resource cleanup remains theirs.
Deadlines do not start watchdog threads or timer services: queued work settles
when dispatched/retired; executing work observes expiry at checkpoints. A
deadline alone never asserts that an external side effect was undone.

`mark_effects(none/possible/committed)` monotonically records external state.
Before starting a possibly partial write/transfer, mark possible; mark committed
only after confirmation. A successful return after a stop request remains success
with committed effects. Failure/cancellation after partial work retains possible
or committed effects. This permits domain-specific reconciliation instead of
inventing rollback. The pure MIDI decoder always has no side effects.

`wait_for` uses steady time. A wait timeout only stops observing and leaves work
unchanged. Runtime workers and browser main threads return `would_block` for an
unfinished result. Event-loop/UI host callbacks must poll `result()` or register
completion, not block their dispatch thread. This facility provides no fixed OS
thread affinity: SerialQueue guarantees FIFO exclusion but may move between
workers. Use existing Thread + EventLoop when an API requires fixed thread
execution. `tests/operation.cpp` verifies both execution contexts.

`then` registers one completion observer, including after a result exists. The
caller supplies a live reply executor and a `TaskScope::Sender`. The copyable
sender holds only a weak admission endpoint; owner close/removal safely rejects
late posts and cancels already queued receiver callbacks. It never revives the
receiver. `completion_submission()` reports whether the reply was admitted;
admission does not guarantee delivery after receiver/executor shutdown. Reply
executors outlive all completion submission attempts, and receiver scopes close
before their captured state is released. Callback exceptions follow the reply
executor's existing failure contract. Do not retain WorkContext references.

`OperationOwner::close` requests cooperative stop before applying TaskScope's
stop-admission, cancel-queued, wait-active, destroy-captures barrier. The owner
must not be destroyed from its own callback or a worker where joining would
block; the existing self_join/would_block contracts remain in force. Results can
outlive this boundary, but receiver callbacks cannot outlive their own scope.

The Emscripten libc++ shipped with the tested toolchain gates standard stop_token
behind `-fexperimental-library`. Runtime exports this compile option on Emscripten
so consumers use the same std::stop_token API; Contracts-only code needs no such
option. No custom stop-token substitute or interpreter is introduced. The tracked
work test is configured as a pthread program with a prewarmed pool and main proxy,
like the other worker-owning runtime tests. The 339 checks also execute as WASM32
under Node. This is not browser-host or full-runtime-suite execution evidence.

## External host completion (0.16)

Use then_on(endpoint, receiver_scope.sender(), completion) for a copyable weak EventLoop::Sender or iiGUI UiExecutor. The operation owns that endpoint value, so a local endpoint can disappear before the worker finishes. Existing then(Executor&) keeps its borrowed-executor lifetime requirement. Receiver removal still suppresses delivery, endpoint expiry is reported by completion_submission, and the two methods share exactly one observer slot. Pending wait_for calls return would_block on a HostLoop owner, as they do on Runtime workers; observe completion asynchronously. TaskScope::at and Sender::at now accept structural TimedTaskExecutor targets. See [host-loop.md](host-loop.md).

---
수정: Codex (GPT-6) · 2026-12-26 00:16 KST · 앱 기능 요청의 의존성 검사, 빌드, 재검증과 C++·C·Python 연동 계약 추가

## 작성·변경 기록

- 변경: Codex | 2026-12-26T00:16:17+09:00 | 앱 기능 요청의 의존성 검사, 빌드, 재검증과 C++·C·Python 연동 계약 추가
