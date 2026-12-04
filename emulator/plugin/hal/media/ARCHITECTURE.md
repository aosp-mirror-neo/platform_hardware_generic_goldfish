# Component: Media HAL (API >= 37 host video decoding and encoding)

**Role:** Host side of the guest `c2.goldfish.{h264,hevc,vp8,vp9,av1}.{decoder,encoder}` components
on API >= 37 images, which reach the host over the vsock `media` HalPlug instead of
`/dev/goldfish_address_space`.
**Location:** `emulator/plugin/hal/media/` **Namespace:** `goldfish::devices::media`

## Integration Guide

| Class / Interface | Bazel Target | Header Path | Description |
| :--- | :--- | :--- | :--- |
| `IMediaDevice` | `:media` | `goldfish/devices/media/media_device.h` | The HAL (`RegisterDevice` takes an `IImageTransfer`). |
| `IImageTransfer` | `:image_transfer` | `goldfish/devices/media/image_transfer.h` | How frames move to and from virtio-gpu resources: `TransferNv12` (bytes), `ReadColorBuffer` (encoder readback). |
| `wire::*` | `:media` | `goldfish/devices/media/media_wire.h` | Request/response framing constants, mirrored by the guest. |
| `MakeVirtioGpuImageTransfer()` | `:virtio_gpu_image_transfer` | `goldfish/devices/media/virtio_gpu_image_transfer.h` | Production `IImageTransfer` over the `virtioGpuGlue*` helpers. |
| `VirtioGpuFrameSink` | `:virtio_gpu_frame_sink` | `virtio_gpu_frame_sink.h` (package private) | I420 -> NV12, frame parking for the QEMU loop. |

## Protocol

Length-prefixed little-endian frames, one response per request, see `media_wire.h`. The parameter
block and the 64-bit ping metadata are the ones the address-space transport uses, so
`//emulator/plugin/media` (`MediaCodecCore`) is shared with the API <= 36 path unchanged. The guest
(`device/generic/goldfish` `codecs/c2/decoders/base/goldfish_media_utils.cpp`, selected by
`ro.boot.qemu.hwcodec.*=3`) opens one connection per memory slot, i.e. per C2 codec component, and
waits for each response before sending the next request. The host keeps a private scratch region per
connection (the 32 slots' parameter/return blocks, a 64 MiB input area for compressed bitstreams,
raw 4K 10-bit encoder frames, or strided 4K 32-bpp `ColorBuffer` readbacks, and a 32 MiB output area
for decoded frames or encoded packets),
copies the request parameters into the addressed slot, rewrites the guest-local data/output offsets
to point at those areas, and returns the host return block. Decoder `GetImage` frames go back inside
the response (`hostColorBufferId < 0`, or no GPU) or are uploaded as NV12 into the named virtio-gpu
resource with `output_len = 0`; encoder `DecodeImage` (`EncodeImage`) requests return the encoded
bitstream inline in the response (after reading the source `ColorBuffer` on `qemu_loop` when a
`resource_id` is supplied).

`testing/guest_media_pipe_wire.h` is a verbatim copy of the guest's framing header
(`codecs/c2/decoders/base/include/goldfish_media_pipe_wire.h`); `media_unittests` drives the device
with its encoder and parses the responses with its decoder. Update both when the format changes.

## Threading Model

- `OnReceive()` (client loop) only reassembles frames and runs a single admission check (bounded to
  64 requests and 64 MiB of effective payload across `pending_reads_`, any in-flight
  `ReadColorBuffer()`, and `queue_`, counting `cb.transfer_size` for encoder `ColorBuffer` reads up
  to 64 MiB, with a lone request always accepted; overflow is answered
  with `kStatusQueueFull` in strict FIFO order behind all earlier admitted requests).
- Encoder requests that read a guest `ColorBuffer` (plus any subsequent requests while reads are in
  flight, to preserve FIFO order) park in `pending_reads_` and run `IImageTransfer::ReadColorBuffer`
  on `qemu_loop` (`FlushIncomingReads`) before entering the worker queue.
- A per-connection worker thread runs `MediaCodecCore::HandlePing()` and sends responses.
- GPU uploads need the BQL: the worker thread parks the frame (NV12 bytes, `PendingNv12Frame`)
  and posts to `qemu_loop`, where the upload runs and the response is sent afterwards. Responses
  queued behind an upload take the same route so ordering is preserved. Never `PostAndWait` /
  `ScopedVmLock`.
- Snapshots: `SaveToSnapshot()` drains any pending `ColorBuffer` reads inline on the QEMU thread,
  waits for the worker thread to go idle (bounded), performs any parked upload inline, then
  serializes the core and any partial wire bytes buffered in `receive_buffer_` (snapshot version 3).
  `LoadFromSnapshot()` + `OnRestore()` rebuild the core and restart the thread.

## Hardware decoding and encoding

`RegisterDevice()` takes the `MediaCodecOptions` of the AVD (`hw_video_decode` /
`vaapi_device` from the `avdstart` device); every per-connection
`MediaCodecCore` runs hardware decoders/encoders through FFmpeg when allowed and falls back to
software otherwise. Backends, fallback rules and the user controls are documented in
[../../media/README.md](../../media/README.md). Snapshot version 2 recorded decoder backends;
version 3 adds drained responses and partial wire frames.

## Dependencies

- **Codec core:** `//emulator/plugin/media`.
- **GPU:** `//emulator/plugin/hal/virtio_gpu_gfxstream:virtio_gpu_glue` (production binding only;
  `virtioGpuGlueImageTransfer`, `virtioGpuGlueImageRead`).
