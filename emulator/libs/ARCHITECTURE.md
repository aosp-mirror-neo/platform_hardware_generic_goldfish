# Component: Emulator Libraries

**Role:** A collection of modular, reusable C++ libraries powering the Goldfish emulator.
**Location:** `hardware/generic/goldfish/emulator/libs`
**Namespace:** `goldfish::*`

## Library Index

### Core & OS Abstractions
| Library | Description | Documentation |
| :--- | :--- | :--- |
| **base** | Smart pointers (`IntrusivePtr`), RAII (`UniqueHandle`). | [Architecture](base/ARCHITECTURE.md) |
| **system** | Abstraction layer for OS services (time, env, system info, `EINTR` wrappers). | [Architecture](system/ARCHITECTURE.md) |
| **windows** | Windows RAII handles (`ScopedFileHandle`, `ScopedRegKey`), `Win32Utils::getErrorString`, and private DACLs. | [Architecture](windows/ARCHITECTURE.md) |
| **process** | Process management, subprocess spawning, and thread control. | [Architecture](process/ARCHITECTURE.md) |
| **os** | OS abstractions (Dynamic library loading). | [Architecture](os/ARCHITECTURE.md) |
| **debug** | Logging and assertion macros. | [Architecture](debug/ARCHITECTURE.md) |
| **logging** | Structured logging primitives and level management. | [Architecture](logging/ARCHITECTURE.md) |
| **cpp** | C++ meta-programming helpers (`Overloaded`). | [Architecture](cpp/ARCHITECTURE.md) |
| **status_macros** | Abseil status macros and status conversion helpers. | [Architecture](status_macros/ARCHITECTURE.md) |
| **synchronization** | Thread synchronization primitives and lock annotations. | [Architecture](synchronization/ARCHITECTURE.md) |
| **timezone** | Host timezone detection (zoneinfo names) for the guest. | [Architecture](timezone/ARCHITECTURE.md) |
| **host-common** | Legacy shared emulator constants (console base port, `.ini`/lock filenames, LCD DPI buckets). | [Architecture](host-common/ARCHITECTURE.md) |

### Async, I/O & Communication
| Library | Description | Documentation |
| :--- | :--- | :--- |
| **async** | Platform-independent async I/O (libuv, QEMU event loop). | [Architecture](async/ARCHITECTURE.md) |
| **sockets** | Cross-platform BSD socket abstractions and loopback utilities. | [Architecture](sockets/ARCHITECTURE.md) |
| **network** | Endpoint resolution, HTTP client (`libcurl`), Netlink parsing, and IOVectors. | [Architecture](network/ARCHITECTURE.md) |
| **http** | Embedded non-blocking HTTP/1.1 micro-framework (`WebServer`). | [Architecture](http/ARCHITECTURE.md) |
| **stream** | Stream I/O adapters and buffering. | [Architecture](stream/ARCHITECTURE.md) |
| **SocketBuffer** | Auto-resizing ring buffer for streaming I/O. | [Architecture](SocketBuffer/ARCHITECTURE.md) |
| **eventing** | Reactive primitives (`ObservableValue`). | [Architecture](eventing/ARCHITECTURE.md) |
| **broadcasting** | Type-safe Pub/Sub (`Topic`, `Ticket`). | [Architecture](broadcasting/ARCHITECTURE.md) |
| **QEMUBH** | C++ wrapper for QEMU Bottom Halves. | [Architecture](QEMUBH/ARCHITECTURE.md) |
| **gsm** | Unicode-to-GSM-7 conversion, UCS-2 validation, SMS address parsing, and SMS PDU encoding. | [Architecture](gsm/ARCHITECTURE.md) |

### Data Structures, Files & Config
| Library | Description | Documentation |
| :--- | :--- | :--- |
| **file** | Cross-platform file helpers (`cp_file`, atomic writes, `ScopedFd`, cross-process file locks, `EnsurePrivateDir`, `ScopedTempDir`). | [Architecture](file/ARCHITECTURE.md) |
| **ini_file** | Key-value `.ini` configuration parser and serializer (`IniFile`). | [Architecture](ini_file/ARCHITECTURE.md) |
| **discovery** | Running-emulator `pid_<pid>.ini` discovery file advertisement. | [Architecture](discovery/ARCHITECTURE.md) |
| **config_dirs** | Host SDK, AVD, user config, and ephemeral temp root discovery (`ConfigDirs`). | [Architecture](config_dirs/ARCHITECTURE.md) |
| **hardware_config** | Hardware properties parser and memory layout configuration. | [Architecture](hardware_config/ARCHITECTURE.md) |
| **file_system_watcher** | Cross-platform directory monitoring and filesystem notifications. | [Architecture](file_system_watcher/ARCHITECTURE.md) |
| **proto_data_store** | Atomic, fixed-size circular storage for Protobuf messages. | [Architecture](proto_data_store/ARCHITECTURE.md) |
| **archive** | Serialization (`IReader`/`IWriter`) with VarInt encoding. | [Architecture](archive/ARCHITECTURE.md) |
| **snapshot** | Per-snapshot metadata layout (`SnapshotStore`), name validation, and 32-bit version encoding. | [Architecture](snapshot/ARCHITECTURE.md) |
| **snapshottable** | `Snapshottable` save/load lifecycle interface for stateful components. | [Architecture](snapshottable/ARCHITECTURE.md) |
| **parsing** | String splitting, key-value parsing, UTF-8/UTF-16 conversion, and type-safe argument streams (`ArgStream`). | [Architecture](parsing/ARCHITECTURE.md) |
| **UniqueIdAllocator** | ID generation and recycling. | [Architecture](UniqueIdAllocator/ARCHITECTURE.md) |
| **fsimage** | Utilities for creating and resizing ext4 and exFAT filesystem images. | [Architecture](fsimage/ARCHITECTURE.md) |
| **storage** | Byte capacity value type (`StorageCapacity`) and binary unit literals. | [Architecture](storage/ARCHITECTURE.md) |

### Telemetry, Testing & Updates
| Library | Description | Documentation |
| :--- | :--- | :--- |
| **metrics** | Clearcut/Studio analytics reporting (`MetricsReporter`, `FakeMetricsWriter`, `PerfStatReporter`). | [Architecture](metrics/ARCHITECTURE.md) |
| **perfetto** | Zero-cost compile-time Perfetto tracing initialization. | [Architecture](perfetto/ARCHITECTURE.md) |
| **update_check** | Asynchronous launcher "Check For Update" (`repository2-3.xml` manifest parser and throttled notifier). | [Architecture](update_check/ARCHITECTURE.md) |
| **test** | Canonical GoogleTest `main()` entrypoint (`:googletest_main`), Windows UTF-8 manifest, and sanitizer hooks. | [Architecture](test/ARCHITECTURE.md) |
| **glib** | Static and shared-library packaging smoke tests for `@glib`. | [Architecture](glib/ARCHITECTURE.md) |

### gRPC & Security
| Library | Description | Documentation |
| :--- | :--- | :--- |
| **grpc_client** | Emulator gRPC client builder and connection monitor. | [Architecture](grpc_client/ARCHITECTURE.md) |
| **grpc_security** | Token authentication, allowlists, and JWK management for gRPC. | [Architecture](grpc_security/ARCHITECTURE.md) |
| **grpc_utils** | Status code translation and async gRPC bridge utilities. | [Architecture](grpc_utils/ARCHITECTURE.md) |
| **adbkey** | ADB key generation, parsing, and authentication keypair management. | [Architecture](adbkey/ARCHITECTURE.md) |

### Graphics, Hardware & Physics
| Library | Description | Documentation |
| :--- | :--- | :--- |
| **gvk** | Goldfish Vulkan wrappers and dispatch tables. | [Architecture](gvk/ARCHITECTURE.md) |
| **ver** | Virtual Environment Renderer (3D scenes, posters, media) using GVK. | [Architecture](ver/ARCHITECTURE.md) |
| **imaging** | Pixel formats and image data containers. | [Architecture](imaging/ARCHITECTURE.md) |
| **display_pipeline** | Slot-backed display frame producer and consumer pipeline. | [Design](display_pipeline/DESIGN.md) |
| **fps_calculator** | Moving average FPS calculation. | [Architecture](fps_calculator/ARCHITECTURE.md) |
| **sensors** | Sensor simulation logic and foldable state. | [Architecture](sensors/ARCHITECTURE.md) |
| **physics** | Physical environment simulation (Inertial, Ambient). | [Architecture](physics/ARCHITECTURE.md) |
| **cpu** | Host CPU feature detection and core topologies. | [Architecture](cpu/ARCHITECTURE.md) |
| **shared_memory** | Cross-platform shared memory mapping. | [Architecture](shared_memory/ARCHITECTURE.md) |
