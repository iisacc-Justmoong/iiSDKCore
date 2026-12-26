# 런타임 설계와 계약

## 책임과 의존성

애플리케이션의 기본 실행 모델은 [Runtime의 멀티스레드·병렬·비동기 처리](parallel-runtime.md)이다. 객체별 SerialQueue에 연결한 쿼리를 기본으로 사용한다. 이 문서의 EventLoop는 단일 실행 영역의 예약·프레임·호스트 이벤트 의미론을 정의하며, 전체 애플리케이션을 하나의 스레드로 제한하지 않는다.
이번 요구사항에 따라 Core에 최소 실행·중단·재개·종료 의미론을 포함한다. `AGENT.md`의 application lifecycle 범위는 “명확한 필요성이 확인되기 전까지” 제외하는 원칙이므로, 제품 공통 실행 상태만 여기서 제공한다. UIKit/AppKit/Win32/Android의 전체 앱 생명주기를 재구현하지 않는다.

0.11.0은 앱·게임 공용 프레임 실행을 [FrameLoop](frame-loop.md)로 제공한다. EventLoop에 인스턴스로 조합하며 입력, 고정 갱신 전·중·후, 일반 갱신, 후처리, 표시 준비·표시, 종료 단계를 구분한다. 고정 시간 누적·보간·제한된 따라잡기, 실제/배속 시간, 일시정지, 콜백별 주기·활성화 및 선행 조건을 제공한다. 이벤트 중심 앱은 EventLoop만 사용하며 연속 프레임을 강제하지 않는다. Unity·Unreal의 공식 실행 모델을 참고하되 엔진·Qt·VM 의존성은 추가하지 않는다.

의존 방향은 제품/상위 SDK → EventLoop·Stream → Core/Time·C++ 표준 라이브러리 및 OS이다. [Thread](thread.md)는 작업 스레드 수명을 소유하고 선택적으로 EventLoop를 구동하며, 외부 HostLoop 연결은 준비 대기를 위해 관리형 Thread를 조합하며 기본 EventLoop는 자체 스레드를 생성하지 않는다. Core/Time은 Runtime을 참조하지 않는다. Emscripten에서는 BrowserLoop와 스레드 호스트 검사가 브라우저 C ABI를 사용한다. Core는 상위 SDK와 Qt를 참조하지 않는다. 장치·미디어 네이티브 API는 독립 동위 모듈 iiDeviceMultimedia가 사용한다. 두 모듈은 서로 의존하지 않으며, 앱이 자체 장치 poll() 호출을 EventLoop·FrameLoop·TaskScope와 조합한다.

객체 간 통신은 [QueryPort](query.md)로 표현한다. 지속 데이터 구독은 [QueryStream](query-stream.md)이 쿼리별 필터·선택 출력·버전·bounded 큐를 조합하여 같은 실행 경로로 전달한다. QueryPort의 비동기 전달이 EventLoop의 실행 단위로 내려가며, EventLoop가 수신 객체나 쿼리 타입에 의존하지 않는다.

생성 이후에도 변경할 멤버 스키마는 [ObjectProperties](object-properties.md)를 인스턴스로 소유한다. 이 계층이 PropertyQuery를 처리하며, QueryPort와 EventLoop는 동적 속성 구현에 의존하지 않는다. 동적 설계·스냅샷의 할당 비용은 아래 고정 큐/버퍼 재사용 보장과 구분한다.

공개 클래스는 `final` 인스턴스이다. 가상 함수, 사용자 상속 계층, 전역 앱 싱글턴은 없다. 객체를 직접 소유하고 참조로 연결한다. 객체는 복사하거나 이동하지 않아 참조의 주소를 안정적으로 유지한다.

## 실행·수명·동시성

- 제출, 취소, 상태 변경, 통계 조회는 다중 스레드에서 호출할 수 있다.
- `poll` 또는 `run`은 한 번에 하나만 실행할 수 있다. 재귀 호출과 동시 호출은 `std::logic_error`이다. 다른 스레드에서 순차 호출은 허용하므로 GUI 스레드 affinity는 호스트가 유지한다.
- 콜백은 실행자를 호출한 스레드에서 직렬 실행된다. 내부 큐 잠금 없이 호출하므로 새 작업 제출이나 타이머 취소가 가능하다.
- 객체 파괴 전에 생산자와 실행 스레드를 종료/join하고 브라우저 드라이버를 정지해야 한다. 콜백 실행 중 자기 루프/드라이버를 파괴하지 않으며, 객체 소멸 중 그 객체로 재진입하지 않는다.
- 참조 캡처는 실행·취소 및 콜백 해제까지 살아 있어야 한다. 콜백은 복사 가능한 `std::function<void()>`이다. 소유권이 필요한 payload는 값으로 캡처한다.
- 큐의 콜백 캡처를 폐기할 때 잠금을 잡지 않는다. `std::function` 이동 후 원본이 비었다고 가정하지 않으며, 빈 함수와 `swap`해 슬롯에 캡처가 잔류하지 않도록 한다.

## 예약, 공정성, 예산

0.7.0의 [시간 기반 런타임](realtime.md)은 주기·상대 마감·주기별 실행량·quantum으로 시간 작업을 예약한다. 준비된 예약은 절대 마감 순서로 실행하고, 동일 마감에서는 continuation을 순환시킨다. 아래의 기존 우선순위 정책은 실행 가능한 시간 예약이 없을 때 적용한다. TimeSlice의 종료 검사와 yield는 협력적 실행이며, 임의 콜백의 강제 선점은 아니다. LiveStream은 같은 예약 경로로 재생 시각과 지연 한도를 적용한다.

`post`는 즉시 작업, `at`은 단조 시계 절대 시각, `after`는 상대 지연, `every`는 양수 주기이다. 과거 deadline과 0 이하 지연은 즉시 실행 가능하다. 비어 있는 콜백, 잘못된 우선순위, 0 이하 주기는 `SubmitError::invalid`이다. 표현 범위를 넘는 미래 시각은 최대 시각으로 포화시킨다.

세 등급이 모두 준비되면 high:normal:background를 4:2:1로 서비스한다. 준비되지 않은 등급은 건너뛰고, 같은 등급 안에서는 제출 순서를 보존한다. 높은 우선순위 작업이 계속 들어와도 background가 굶지 않는다. 실행 중 새로 제출된 작업도 남은 예산 내에서 처리할 수 있다.

`PumpBudget`의 콜백 수 또는 시간 한도에 도달하면 호스트로 반환한다. `poll`의 0 예산은 아무것도 실행하지 않으며 음수 시간은 예외이다. 양수 예산은 준비된 콜백 하나가 반드시 시작되도록 하여 극히 작은 예산에서 무한 재검사를 막는다. `run`과 `BrowserLoop`의 0 예산은 무한 공회전을 막기 위해 예외이다. 콜백을 선점하지 않으므로 단일 콜백과 큐 검색 시간이 예산을 넘을 수 있다. 긴 계산과 blocking I/O는 외부 작업 스레드에서 수행하고 완료를 `post`한다. 오디오 하드 리얼타임 콜백용 무잠금 런타임이 아니다.

주기 작업은 최초 위상을 유지하고 지연된 횟수를 `missed_ticks`로 기록해 건너뛴다. 과거 타이머를 한꺼번에 실행하지 않는다. 고정 시간 갱신이 필요한 소비자는 FrameLoop의 제한된 누적기를 사용한다. 적분·물리 계산 자체와 미디어 타임스탬프 동기화의 도메인 의미는 상위 모듈에서 구현한다.

미래 기한, 준비된 우선순위 작업, 실시간 작업의 마감을 각각 인덱스로 유지한다.
I/O·실시간 예약·일반 작업이 섞여 있어도 작업 선택과 다음 기한 조회는 전체 활성
슬롯을 순회하지 않는다. 제출·신호·I/O 준비·취소·기한 도래 시 해당 항목의 인덱스를
갱신하며, 준비된 실시간 예약은 마감 순으로 선택하고 나머지는 4:2:1 정책을 적용한다.
인덱스 삽입·수정·제거는 O(log n), 다음 후보 조회는 O(1)이다. 한 번에 여러 기한이
도래하면 그 항목들을 각각 준비 상태로 이동한다. 실행 가능한 실시간 예약은 대량의
일반 기한을 준비 상태로 옮기기 전에 먼저 선택한다. 인덱스 저장 공간이 새로운
최대 사용량으로 성장할 때는 할당과 기존 항목 복사가 발생할 수 있다. I/O 네이티브 대기를 구성하거나
준비 상태를 확인할 때는 등록된 I/O 목록을 사용하며, 실시간 예약의 접수·반환 시
예약량 계산은 실시간 예약 목록을 사용한다.

## 취소, 예외, 종료

토큰은 루프 식별자·슬롯·세대를 가진 불투명 값이다. 다른 루프의 토큰과 재사용 전 슬롯 토큰은 무효이다. token.cancel()/pending()은 실행자 제거 후 안전하게 false를 반환한다. 예약된 작업 취소는 내부 잠금 밖에서 캡처를 파괴하고, 파괴 완료 후 슬롯을 해제한다. 이미 선택되어 실행 중인 콜백은 선점할 수 없으며 취소 시 다음 주기만 막는다. 실행과 캡처 파괴 중 슬롯도 capacity에 포함하므로 capacity=1인 콜백·소멸자가 새 작업을 넣으면 `full`일 수 있다.

`EventLoop`는 기본적으로 `CallbackFailurePolicy::isolate`를 사용한다. 예외를 던진 작업을 한 번 처리한 것으로 집계하고 슬롯을 정리한다. 실패한 주기 작업은 다시 예약하지 않으며 같은 `poll`이나 `run`은 남은 예산 안에서 다른 작업을 계속한다. 원래 예외를 받아 직접 복구하는 드라이버는 `EventLoop(capacity, CallbackFailurePolicy::propagate)`를 선택할 수 있다. 이때 호출자는 실패한 콜백의 예외를 직접 처리해야 한다. `BrowserLoop`의 드라이버까지 도달한 실패는 C 콜백 안에서 보관하고 `rethrow_if_failed()`로 전달한다.

상태는 `ready → suspended → ready` 또는 `ready/suspended → stopped`이다. 중단은 큐를 보존하고 새 제출도 받지만 콜백을 실행하지 않는다. 진행 중 콜백은 끝까지 실행된다. 중단 중 시간은 계속 흐르므로 재개 시 만료된 주기 작업은 한 번 실행하고 놓친 tick을 건너뛴다.

`request_stop()`은 최종 상태이다. 새 작업을 거절하고 대기 중 실행자를 깨우며, 이후 dispatch를 막는다. 미실행 작업과 타이머의 캡처를 즉시 취소·파괴하고 슬롯을 반환한다. 진행 중 콜백은 끝까지 실행되고 이후 캡처와 슬롯을 해제한다. 외부 실행 드라이버를 정지·join한 뒤 EventLoop를 파괴한다. 종료 후 재시작은 새 EventLoop 인스턴스로 한다. 객체별 작업만 제거할 때는 [TaskScope](cleanup.md)를 사용한다.

## 메모리 재사용과 스트림

EventLoop의 `capacity`는 실행·대기·캡처 정리 중인 작업을 합친 고정 상한이다.
초기 슬롯은 최대 64개를 확보하고, 실제 접수가 늘면 상한 안에서 슬롯과 인덱스의
저장 공간을 늘린다. 슬롯 주소는 성장 중에도 안정적이며 반환된 저장 공간은 재사용한다.
새 최대 동시 사용량에 도달하는 접수는 할당할 수 있다. Stream의 순환 버퍼는 생성 시
정한 용량을 사용한다. 포화는 `SubmitError::full` 또는 `try_push`의 `false`로 반환하며,
호출자가 폐기·재시도·생산 속도 조정을 결정한다.

I/O 전용 데이터는 요청이 있을 때 확보한다. 실시간 예약은 재사용할 저장 공간 하나를
미리 준비하며, 동시 사용량이 늘면 추가로 확보한다. 완료·취소 시 캡처와 자원을
해제한 다음 저장 공간만 재사용한다. 일반 작업 슬롯은 사용하지 않는 I/O 버퍼나
실시간 콜백 저장소를 각각 보유하지 않는다.

`Stream<T>`는 mutex로 보호한 다중 생산자·다중 소비자 FIFO이다. `reject`는 가득 차면 새 값을 거절하고, `drop_oldest`는 가장 오래된 값을 버려 최신 샘플을 유지한다. 폐기/거절 횟수를 조회할 수 있다. `close` 후 생산은 거절하지만 남은 데이터는 소비한다. `drained`는 닫혔고 비어 있음을 뜻한다. 생산 함수는 값 인자를 받으므로 실패하더라도 전달한 값이 소비될 수 있다. 재시도할 payload는 호출자가 보존한다.

T는 noexcept 이동 생성·이동 대입이 필요하다. T의 이동/소멸은 버퍼 잠금 중 실행될 수 있으므로 같은 Stream으로 재진입하지 않아야 한다. `std::array`로 고정 크기 프레임을 보관하거나, 수명을 외부에서 보장할 때 `std::reference_wrapper`로 이미 할당한 데이터를 전달할 수 있다.

큐/버퍼 재사용과 전체 애플리케이션 무할당은 다른 보장이다. 콜백 캡처와 T 내부 메모리, 브라우저 및 OS는 별도이다. `tests/reuse.cpp`는 준비된 루프와 int 스트림을 1만 회 사용해 일반 `operator new` 추가 호출이 0인지 검증한다. malloc 전체나 임의 payload의 무할당을 검사하는 벤치마크는 아니다.

## 호스트와 플랫폼

독립 네이티브 프로세스는 `run()`을 사용한다. 조건 변수는 가장 이른 deadline까지 대기하고 제출·취소·상태 변경에 깨어난다. iOS·Android 및 OS 이벤트 루프를 소유한 GUI에서는 프레임/타이머/이벤트 처리 지점에서 `poll()`한다. `next_deadline()`은 다음 wake 시각을 정하는 참고 스냅샷이며 다른 스레드의 제출로 바뀔 수 있다. 외부 루프의 wake 연결은 호스트가 제공해야 한다. 이 버전은 CFRunLoop/Win32 메시지/ALooper/epoll 등록기를 포함하지 않는다.

`BrowserLoop(FrameLoop&)`는 명시적으로 시작한 화면 프레임을 requestAnimationFrame으로 구동한다. EventLoop 전체를 suspend하면 프레임 요청을 중단하고 resume 신호로 다시 예약한다. FrameLoop의 scaled 일시정지는 별도의 계약이므로 unscaled 프레임을 계속 구동한다. `BrowserLoop(EventLoop&)`는 제출·취소·상태 변경과 실제 타이머 기한에 반응하며 유휴 상태에서는 프레임이나 반복 타이머를 요청하지 않는다. 두 모드는 해당 EventLoop의 유일한 HostLoop 연결을 점유하고 수동 I/O 호스트로 동작하므로, 별도의 HostLoop를 중복 연결하거나 브라우저가 지원하지 않는 네이티브 장치 준비 알림을 가정하지 않는다. 객체는 main 반환 후에도 살아 있어야 하며 브라우저 메인 스레드에서 start/stop/조회한다. 소유한 콜백 안에서 운전자 자체를 파괴하지 않는다. 여러 루프를 독립적으로 연결할 수 있다. 브라우저의 백그라운드 탭 제한으로 실행이 지연될 수 있으며 지속 실행은 보장하지 않는다.

공식 플랫폼 근거:

- [Emscripten runtime environment](https://emscripten.org/docs/porting/emscripten-runtime-environment.html): 브라우저에 제어권을 돌려주는 반복 실행.
- [Emscripten HTML5 API](https://emscripten.org/docs/api_reference/html5.h.html): animation frame 등록과 취소.
- [Apple CFRunLoopWakeUp](https://developer.apple.com/documentation/corefoundation/cfrunloopwakeup(_:)): native host의 source와 wake 관리 경계.
- [Android NDK Looper](https://developer.android.com/ndk/reference/group/looper): Activity 호스트의 native event polling 경계.

## 교차 빌드

각 구성이 독립적인 `build/` 디렉터리를 갖도록 루트 `build/` 아래에 둔다.

```sh
# 브라우저 / Node
emcmake cmake -S . -B build/wasm/build -DCMAKE_BUILD_TYPE=Release
cmake --build build/wasm/build --parallel 4
ctest --test-dir build/wasm/build --output-on-failure
python3 -m http.server 8765 --bind 127.0.0.1 --directory build/wasm/build
# http://127.0.0.1:8765/iiSDKCoreLive.html
# http://127.0.0.1:8765/iiSDKCoreBrowserTests.html

# iOS 기기 라이브러리
cmake -S . -B build/ios-arm64/build -DCMAKE_SYSTEM_NAME=iOS \
  -DCMAKE_OSX_SYSROOT=iphoneos -DCMAKE_OSX_ARCHITECTURES=arm64 \
  -DCMAKE_OSX_DEPLOYMENT_TARGET=15.0 -DBUILD_TESTING=OFF \
  -DIISDKCORE_BUILD_EXAMPLES=OFF -DCMAKE_BUILD_TYPE=Release
cmake --build build/ios-arm64/build --parallel 4

# Android. ANDROID_NDK는 설치된 NDK 디렉터리이다.
cmake -S . -B build/android-arm64/build \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-26 \
  -DCMAKE_BUILD_TYPE=Release
cmake --build build/android-arm64/build --parallel 4
```

WASM은 Emscripten 대상이며 IISDKCORE_WASM_THREADS 기본값은 ON이다. pthread 워커에서는 Runtime, Thread와 EventLoop::run을 사용할 수 있으며 브라우저 메인 스레드에서는 BrowserLoop/poll을 사용한다. 단일 스레드 제한 구성은 명시적으로 OFF를 지정한다. 빌드·호스트 설정은 [스레드 계약](thread.md), 실제 실행 결과는 [검증 기록](validation.md)에 정의한다. WASI는 미지원이며 iOS·Android Core 빌드는 앱 스토어 배포 또는 물리 장치 검증과 동일하지 않다.

## 외부 호스트 연결 (0.16)

HostLoop는 기존 EventLoop에 외부 호스트의 깨우기 함수를 연결하고 펌프의 소유 스레드를 고정한다. 직접 제출·토큰 취소·일시정지·재개·종료와 I/O 준비가 같은 통지 경로를 사용한다. 기본 EventLoop는 스레드를 생성하지 않으며, HostLoop의 선택적 준비 대기만 관리형 Thread를 사용한다. 완료 콜백은 여전히 호스트 스레드에서 실행한다. 상세 계약은 [host-loop.md](host-loop.md)이다.


기본 빌드에는 모듈과 활성화된 테스트만 포함하며 런타임 예제는 포함하지 않는다. 예제와 그 예제에 연결된 검사가 필요한 경우 `IISDKCORE_BUILD_EXAMPLES=ON`을 명시한다.

이전 크로스 플랫폼 조사에 사용된 Linux·Windows 툴체인과 소스 스냅샷은 `resources/.recovery/core-history-20261030/`에 보존한다. 과거 툴체인 설정에 기록된 `build/` 절대 경로는 당시 경로이며 재사용 전에 현재 위치로 조정해야 한다.

설치 소비자 검사는 결과를 표준 출력으로 보고하고 임시 스테이징을 정리한다. 별도 결과 JSON을 `build/`에 남기지 않는다.

## 실패 관찰과 I/O 대기

- `failure_count()`는 누적된 실패 수이다. 기본 정책에서 `take_failure()`는 보관 중인 첫 예외를 한 번만 꺼낸다. 예외를 꺼내도 누적 수는 유지된다. 추가 예외를 무제한 보관하지 않으므로 작업별 결과가 필요하면 각 요청의 완료 경로를 사용한다.
- 반환값이 없는 네이티브 콜백은 `Sender::report_failure(std::current_exception())`로 복구한 실패를 보고할 수 있다. 이 호출은 별도 작업을 예약하지 않는다. 사용자 캡처와 예외 객체를 해제할 때 루프 잠금을 보유하지 않아야 재진입할 수 있다.
- I/O 대기 준비나 대기 자체가 실패하면 그 대기에 참여한 미완료 요청에 `io::ErrorCode::system_error`를 돌려준다. 대기 도중 새로 등록된 요청과 이미 완료된 요청은 제외한다. 실패한 작업의 외부 부작용은 자동으로 되돌리거나 재시도하지 않는다.

---
수정: Codex (GPT-6) · 2026-12-26 00:09 KST · 이벤트 예외 격리, I/O 대기 범위와 예외 회수 계약을 명시한다.

## 작성·변경 기록

- 변경: Codex | 2026-12-26T00:09:13+09:00 | 이벤트 예외 격리, I/O 대기 범위와 예외 회수 계약을 명시한다.
