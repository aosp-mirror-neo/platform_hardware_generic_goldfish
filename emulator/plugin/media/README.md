# Host video codec core (`//emulator/plugin/media`)

Host side of the guest `c2.goldfish.{h264,hevc,vp8,vp9,av1}.{decoder,encoder}` components, shared by
the two transports: the `goldfish_address_space` media subdevice (API <= 36,
`emulator/plugin/legacy/goldfish_address_space/`) and the vsock `media` HalPlug (API >= 37,
`emulator/plugin/hal/media/`, see its [ARCHITECTURE.md](../hal/media/ARCHITECTURE.md)).

`MediaCodecCore::HandlePing()` dispatches the guest's ping metadata and slot parameter blocks to
one `Media{H264,Hevc,Vpx}Decoder` or `MediaVideoEncoder`. Each decoder session inherits from
`MediaFfmpegDecoderBase`, which owns one `MediaFfmpegVideoHelper` per guest decoder instance. The
helper turns compressed packets into 8-bit I420 frames in the floor-chroma layout of
`I420FrameSize()` (`include/goldfish/media/GoldfishMediaDefs.h`); the decoders hand them to the
guest (copy into the slot) or to the injected `MediaFrameSink` (GPU upload). Snapshots keep the
compressed packets since the last key frame (`MediaSnapshotHelper`) and replay them on load.
`MediaVideoEncoder` shares its slot wire layout with `media_device` via
`VideoEncoderPingInfoParser` and splits input conversion (`encoder_frame_convert`), dynamic
`libx265` (`x265_dynamic_encoder`), and H.264 / HEVC `I_PCM` fallbacks (`h264_pcm_encoder` for
platforms without `libx264` such as `windows-aarch64`, and `hevc_pcm_encoder` for platforms without
`libx265`) into dedicated modules.

## Hardware decoding

`MediaFfmpegVideoHelper` uses libavcodec's hwaccel path when `MediaCodecOptions::allow_hw_decode`
is set: at `Init()` it walks `avcodec_get_hw_config()` for the device types of
`HwDeviceTypePriority()` and attaches the first one `av_hwdevice_ctx_create()` can create.

| Host | Device types tried, in order | Readback format |
| :--- | :--- | :--- |
| macOS | `videotoolbox` | NV12 (P010 for 10-bit) |
| Windows | `d3d11va`, `cuda` (NVDEC) | NV12 / P010 |
| Linux | `cuda` (NVDEC), `vaapi` (render node from `ANDROID_EMU_VAAPI_DEVICE`, else FFmpeg's `/dev/dri/renderD128`) | NV12 / P010 |

The device contexts are shared process-wide by `HwDeviceRegistry` (one per type; a backend that is
not compiled into our FFmpeg or not usable on this host is probed once and remembered as such).

**Readback.** A hardware frame is copied to system memory with
`av_hwframe_transfer_data()`, cropped to its display size (`av_frame_apply_cropping()`: hardware
surfaces are 16/64-aligned and carry `crop_*`), split from NV12 / downconverted from P010 into the
I420 layout (`frame_convert.h`), and then takes the same path as a software frame (guest copy or
`MediaFrameSink::UploadI420`). The CPU still touches every pixel once; the decode itself and the
bitstream parsing are off the CPU.

**Fallback rules** (all transparent to the guest, logged once per decoder):

- no device for any type, the decoder has no hwaccel for that type, or `avcodec_open2()` fails
  → the helper opens a plain software context (`Init()` never fails because of hardware);
- the decoder never offers the hardware pixel format in `get_format` (the stream's profile is
  beyond the hardware, or libavcodec retries after a failed hwaccel setup) → software decoding
  continues in the same context;
- a hard error from `avcodec_send_packet()` / `avcodec_receive_frame()` while hardware frames are
  selected, or a failed readback → the helper reopens in software and raises a fallback request;
  the decoder re-feeds the packets since the last key frame from `MediaSnapshotHelper` (frames the
  guest already received are dropped by pts, so there is neither a gap nor a duplicate) and never
  tries hardware again for that instance.

**Control.** The launcher passes `hw_video_decode=true|false` (and `vaapi_device=`) to the plugin
with the `avdstart` device: on by default, off with `-no-hw-video-decode`; the environment
variable `ANDROID_EMU_MEDIA_HW_DECODE=0|1` overrides the flag. `AvdExtendedUniverse` turns this
into `MediaCodecOptions` (`allow_hw_decode`), handed to the `media` HalPlug explicitly and set as
`MediaCodecCore::SetDefaultOptions()` for the address-space subdevice (created on a guest ping
inside the device model). The compiled-in default is software only, so unit tests are
deterministic; `media_decoder_test` has `MediaHwDecodeTest.*` for the device selection, the
fallbacks (forced through `HwOptions` test hooks), the readback cropping and the registry.

**Snapshots.** Each decoder writes its backend tag (0 = software, else the `AVHWDeviceType`) after
its "has context" flag; the loader ignores it and re-selects for the host it runs on, since only
compressed packets are replayed. Both transports bumped their snapshot version for this field.
