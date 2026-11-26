# Component: Hardware Abstraction Layers (HALs)

**Role:** Implements the host-side logic for various emulated Android hardware devices.
**Location:** `hardware/generic/goldfish/emulator/plugin/hal`
**Namespace:** `goldfish::devices`

> [!IMPORTANT]
> **Agent Playbook:** Before implementing or reviewing HAL devices, read [`AGENTS.md`](AGENTS.md) for `IConnectorRegistry` registration (`RegisterHalDevice` vs. `RegisterHalQemuDevice`), wire-framing rules, `client_loop` vs. `qemu_loop` threading invariants, `ObservableValue` lock-ordering, and `TestConnectorRegistry::Close()` teardown rules.

## Infrastructure
The HALs communicate with the guest using a shared infrastructure stack:
1.  **Connector (`emulator/plugin/hal/connector`):** The "Physical Layer" defining Plugs and Sockets.
2.  **Plug (`emulator/plugin/hal/plug`):** The thread-safe "Device Layer" base class (`HalPlug`) that isolates HALs from QEMU threading.
3.  **Transport (`emulator/plugin/vsock_goldfish`):** The virtio-vsock backend moving data between Guest and Host.

## Device Index

### Core Services
| HAL | Role | Protocol | Documentation |
| :--- | :--- | :--- | :--- |
| **bootproperties** | Serves build props to `init`. | QEMUD | [Architecture](bootproperties/ARCHITECTURE.md) |
| **guest-status** | Tracks boot lifecycle. | QEMUD | [Architecture](guest-status/ARCHITECTURE.md) |
| **clipboard** | Syncs clipboard text. | Custom | [Architecture](clipboard/ARCHITECTURE.md) |

### Sensors & Input
| HAL | Role | Protocol | Documentation |
| :--- | :--- | :--- | :--- |
| **sensors** | Accelerometer, Gyro, etc. | QEMUD Sensors | [Architecture](sensors/ARCHITECTURE.md) |
| **fingerprint** | Fingerprint reader. | QEMUD | [Architecture](fingerprint/ARCHITECTURE.md) |
| **gps** | Location provider. | QEMUD GPS | [Architecture](gps/ARCHITECTURE.md) |

### Multimedia & Automotive
| HAL | Role | Protocol | Documentation |
| :--- | :--- | :--- | :--- |
| **camera** | Webcams and virtual scenes. | Goldfish Camera | [Architecture](camera/ARCHITECTURE.md) |
| **multidisplay** | Secondary and foldable displays. | QEMUD / Virtio | [Architecture](multidisplay/ARCHITECTURE.md) |
| **media** | Host video decoding for API >= 37 guests. | Custom (media_wire.h) | [Architecture](media/ARCHITECTURE.md) |
| **virtio_gpu_gfxstream** | 3D graphics card (gfxstream renderer). | Virtio GPU | [Architecture](virtio_gpu_gfxstream/ARCHITECTURE.md) |
| **vehicle** | Android Automotive Vehicle HAL (VHAL). | VSOCK / QEMUD | [Architecture](vehicle/ARCHITECTURE.md) |
| **xr** | Android XR input/state and lighting HALs (`xr_service`, `xrlightsservice`). | QEMUD | [Architecture](xr/ARCHITECTURE.md) |
| **unix_pipe** | Proxy to Host UDS. | Raw Stream | [Architecture](unix_pipe/ARCHITECTURE.md) |

### Shared
| Library | Role | Documentation |
| :--- | :--- | :--- |
| **common** | Shared interfaces (Reset). | [Architecture](common/ARCHITECTURE.md) |
| **connector** | Device Registry & Cable. | [Architecture](connector/ARCHITECTURE.md) |
| **plug** | Thread-safe HAL Base Class. | [Architecture](plug/ARCHITECTURE.md) |
