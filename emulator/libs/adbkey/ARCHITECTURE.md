# Component: ADB Secrets

**Role:** Manages ADB authentication keys (RSA).
**Location:** `hardware/generic/goldfish/emulator/libs/adbkey`
**Namespace:** `goldfish::adb`

## Integration Guide
| Class / Interface | Bazel Target | Header Path | Description |
| :--- | :--- | :--- | :--- |
| `AdbKeyResult` | `:adbkey` | `include/goldfish/adb/adbkey.h` | Result of `EnsurePrivateAdbKey` (`private_key_path` and whether the key file was `newly_created` during this call). |
| `GetPrivateAdbKeyPath` | `:adbkey` | `include/goldfish/adb/adbkey.h` | Locates the private key (`adbkey`), copying from `$HOME/.android/adbkey` if needed. |
| `EnsurePrivateAdbKey` | `:adbkey` | `include/goldfish/adb/adbkey.h` | Ensures `adbkey` exists by delegating generation to `adb keygen` atomically under a file lock. |
| `PubkeyFromPrivkey` | `:adbkey` | `include/goldfish/adb/adbkey.h` | Derives the Android ADB public key string (`<base64> <user>@<host>`) from a PEM private key. |
| `ResolveHostAdbPublicKey` | `:adbkey` | `include/goldfish/adb/adbkey.h` | Ensures `adbkey` exists and returns its public key string, making a running host ADB server reload a newly generated key (see **Host ADB Server Reload**). |
| `ScopedFakeAdbKeygen` | `:test_support` | `include/goldfish/adb/testing/adbkey_test_support.h` | Hermetic test helpers for RSA key generation (`GenerateTestAdbPrivateKey`), stub `adb` binaries, fake `adb keygen` subprocess execution, and a fake host ADB server (`MockAdbKillServer`) that `ScopedDefaultAdbClientPort` installs as the default client port. |

## Critical Infrastructure
* **Key Discovery:** Searches the configured Android user directory and falls back to copying from `$HOME/.android`.
* **Key Generation:** When `adbkey` is missing, `EnsurePrivateAdbKey` locates the host `adb` binary (`sdk_directory/platform-tools` or `PATH`), acquires a `ScopedFileLock` on `adbkey`, runs `adb keygen` into temporary files, and atomically moves them into place.
* **Host ADB Server Reload:** A host ADB server that started before a key existed has to reload it. When `adbkey` is missing in the shared user directory, `ResolveHostAdbPublicKey` treats key generation and server reload as all-or-nothing: if `ANDROID_ADB_SERVER_PORT` is unset, empty, or resolves to the default client port, it generates a key and sends `host:kill` (`AdbHostServer::killServer`) to that port. If `ANDROID_ADB_SERVER_PORT` selects another valid port or is not a valid port in `1..65535`, neither key generation nor `host:kill` runs, and an actionable error status is returned so callers skip guest key injection and warn instead (an existing readable `adbkey` is still used without touching the server).
* **Format Conversion:** Includes utilities (`internal::AndroidPubkeyEncode`, `PubkeyFromPrivkey`) to convert BoringSSL RSA keys into the binary/base64 format expected by guest `adbd`.

## Dependencies
* **File & Locking:** `//emulator/libs/file`, `//emulator/libs/file:file_lock` (Atomic key replacement and cross-process keygen serialization).
* **Process:** `//emulator/libs/process` (Invoking `adb keygen`).
* **System:** `//emulator/libs/system` (Environment variables and home directory discovery).
* **Crypto:** `@boringssl//:ssl` (RSA key parsing and Android pubkey encoding).

## Threading Model
* **Thread & Process Safe:** `EnsurePrivateAdbKey` serializes concurrent key generation across threads and processes using `ScopedFileLock` and process/sequence-unique temporary paths.
