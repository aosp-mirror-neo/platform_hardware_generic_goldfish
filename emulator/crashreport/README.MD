# Crash reporting module

This module provides functionalities for easily integrating crash reporting into your code. It leverages several key components:

- Crash Uploader Tool: This tool examines crash dumps (with symbol information available) and facilitates their upload to Google.
- Crash Consent Providers: These determine whether a crash should be uploaded, allowing you to choose the suitable provider for your application and link it into your final executable.
- Annotation Tools: This set of classes enables you to create annotations and leave breadcrumbs within your code, which can be used for detailed crash report analysis.
- Hang Detector: This class monitors the application's responsiveness by requiring a heartbeat at regular intervals. If the heartbeat is absent, it triggers a crash to ensure timely problem identification.

This module simplifies the integration of crash reporting, enabling you to effectively capture and analyze crashes, ultimately improving your application's stability and user experience.

## Privacy and Upload Boundary

Crash reporting treats a minidump leaving the user's machine as the privacy boundary rather than filtering data during crash capture:

- **Full local capture**: Crashpad always writes complete local minidumps—including when metrics sharing is disabled (`-no-metrics` or `ANDROID_EMULATOR_NO_METRICS`)—so developers and users can debug local crashes with full paths, logs, and stack context, and runtime logging stays free of sanitization overhead.
- **Per-minidump upload eligibility**: Each minidump records the session's metrics consent status when captured. Any minidump tagged as captured while opted out is kept only for local inspection and is **never** uploaded, even if a later emulator session runs with metrics enabled.
- **Upload-time PII scrubbing**: Before an eligible minidump is transmitted, the `goldfish` crash uploader post-processes the dump to redact host paths, custom snapshot names, and sensitive CLI values in every string annotation, whatever its name (logs, breadcrumbs, module crash info), strip host directory prefixes from module and Windows PEB paths, trim initial `argv` and environment frames from the POSIX main-thread stack, and drop large guest RAM slices. Filtering lives in `goldfish` rather than `external/crashpad` so upstream Crashpad merges stay clean, and automated build infrastructure can bypass scrubbing with `ANDROID_EMU_SCRUB_CRASH_PII=0`.
- **Local PII visibility**: When inspecting a local minidump with the `crashreport` CLI tool, full local values remain visible while spans that would be stripped on upload are dimmed in color output (`--color=auto` / `always`) or labeled `[filtered on upload: ...]` (`--color=never`).
