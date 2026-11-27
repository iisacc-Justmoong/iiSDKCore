# iiSDKCore 0.6.0 runtime assessment against Qt Core

Current 0.17 update: immutable indexed resource packs, aligned native mappings and the external Builder resource compiler are implemented; see [resources](resources.md). The comparison list below retains its historical version/evidence scope. Native codecs and GUI rendering remain in upper modules.

Current 0.13 foundation boundary: Core has no feature-SDK dependency. Contracts
are independently imported; file creation/atomic publication/presentation moved
to the optional iiFileProvider CoreIO adapter. UTF-8/bytes/structured Value and
execution admission contracts are shared without Qt. See
[the implemented architecture](foundation-architecture.md). This is foundation
work, not proof that all consuming Qt modules or applications have migrated.

This is the 0.6.0 evidence snapshot. The later 0.7.0 time-driven scheduling and live playout contract is documented in [realtime.md](realtime.md), with its own validation record. The later 0.8.0 [modern core families](modern-core.md) add implemented animation, parallel transforms, immutable shared snapshots, plugin loading, atomic file replacement and event filtering. The later 0.9.0 [data type serialization](serialization.md) supplies a bounded typed CBOR profile and registered DynamicValue envelopes. The test counts and missing-feature statements below belong to the 0.6.0 snapshot.

Current boundary update: Core 0.12.0 moves all Hardware/Protocols device and media code, native backends and their dependencies to [iiDeviceMultimedia](../../iiDeviceMultimedia/README.md). Device 0.2 and Core are independent peers composed by applications through host polling. The list below remains a historical 0.6.0 snapshot.

Assessment date: 2026-10-06. This evaluates the current source and recorded build/runtime evidence, not API names or planned capabilities. The conclusion is that iiSDKCore now provides an implemented, tested foundation for bounded scheduling, object communication, cleanup and native I/O. It remains an early platform foundation with incomplete device coverage and production validation. It cannot yet be treated as a complete replacement for Qt Core across the supported product fleet.

## Comparison boundary

The official [Qt Core overview](https://doc.qt.io/qt-6/qtcore-index.html) describes object communication/properties/ownership, threading, resources, I/O, containers, serialization, IPC and plugins. [QObject](https://doc.qt.io/qt-6/qobject.html) anchors its object model. Bluetooth and audio belong to the separate [Qt Bluetooth](https://doc.qt.io/qt-6/qtbluetooth-index.html) and [Qt Multimedia](https://doc.qt.io/qt-6/qtmultimedia-index.html) modules. iiSDKCore's requested hardware additions therefore extend the comparison beyond Qt Core's module boundary. Neither a larger API count nor folding more families into Core proves greater completeness.

- Area: Scheduling and event dispatch; Qt reference: Event system, threading; iiSDKCore implementation and evidence: EventLoop post/timer/periodic scheduling, priority, bounded capacity, cancellation identities, pump budgets, native Channel readiness; Assessment: Functional and tested. A callback/native call can exceed the cooperative budget; no hard realtime claim.
- Area: Object communication and properties; Qt reference: Signals/slots, meta-object and property systems; iiSDKCore implementation and evidence: Typed QueryPort, ObjectProperties, selected-field responses, member trees and DynamicValue; Assessment: Tested in-process contracts. Runtime type metadata is not a stable plugin/wire ABI or a QML engine.
- Area: Ownership and removal; Qt reference: QObject ownership and destruction; iiSDKCore implementation and evidence: TaskScope, explicit close, SerialQueue/QueryPort teardown, Scene subtree retirement, Hardware endpoint quiescence; Assessment: Strong explicit lifecycle contracts and reuse tests. Owners must respect callback/worker close restrictions. OS pairing state and allocator RSS are separate ownership domains.
- Area: Threads and parallel work; Qt reference: Threading classes; iiSDKCore implementation and evidence: Owned Thread, Runtime workers and per-object SerialQueue; Assessment: Cancellation, join, ordering and exception behavior tested. Shutdown is cooperative.
- Area: I/O and device families; Qt reference: Core I/O; additional device/media modules; iiSDKCore implementation and evidence: Channel/AsyncIO plus native USB/HID, BLE, PCM and MIDI; Assessment: macOS native execution is proven for inventory, audio queue setup and virtual MIDI. Linux/Windows are cross-build evidence; Android/WASM device bridges remain absent.
- Area: General application utilities; Qt reference: Resources, serialization, IPC and plugins; iiSDKCore implementation and evidence: PathRoot, File, BinaryCursor, Deadline, diagnostics, dependency graph and service references; Assessment: Useful bounded building blocks. No corresponding complete resource compiler, JSON/CBOR framework, plugin ABI, localization or IPC framework is delivered by this source tree.
- Area: Application and game hosting; Qt reference: Host/application event system; iiSDKCore implementation and evidence: Standalone run or externally pumped poll; Scene, HostSession and Timeline foundations; Assessment: Shared runtime use is viable. Windowing, rendering, UI, physics and asset pipelines require upper modules and are not established by these tests.
- Area: Packaging and platform proof; Qt reference: Framework module packaging; iiSDKCore implementation and evidence: CMake package 0.6.0, 33 matching installed headers, installed consumer 6/6; native/sanitizer 24/24 and WASM 22/22; Assessment: Reproducible local proof exists. Remote CI execution, broad physical hardware and shipped product integration remain unverified.

The Qt references establish the comparison categories, not comparative speed, memory use or reliability. No paired Qt benchmark or endurance run was performed. A numerical completeness percentage would mix unrelated scope and evidence levels and is not justified.

## Use decision

Use iiSDKCore now for new Qt-free runtime logic that fits its documented queue, query, threading, file/serial and supported device contracts. Keep platform service requirements explicit, including BlueZ/ALSA, Windows COM lifetime, Apple usage descriptions and the distinction between Windows MIDI 1.0 and optional MIDI 2.0.

Treat full cross-platform product adoption as requiring native execution on Linux/Windows/iOS, an Android device host bridge, physical USB/HID/BLE/audio/MIDI regression coverage and long-running teardown/load tests. Integrate an actual application and a game host before asserting fleet-wide replacement. Do not add unrelated Qt features solely to match a catalog; implement a missing facility when a real consumer requires it.

Detailed hardware limits and cleanup rules are in [hardware.md](hardware.md). Exact build/runtime results and unverified remainder are in [validation.md](validation.md).
