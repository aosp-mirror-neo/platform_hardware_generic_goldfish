// Copyright 2026 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "android/crashreport/log_sanitizer.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "absl/container/inlined_vector.h"
#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"

namespace android::crashreport {
namespace {

constexpr std::string_view kDefaultBootSnapshot = "default_boot";
constexpr size_t kMaxSpacedPathLookaheadTokens = 3;
constexpr size_t kMaxNormalizedKeyLen = 64;

// Canonicalized (lowercase, '_' mapped to '-') property keys whose values carry
// user paths, identifiers, or credentials.
constexpr auto kSensitiveKeys = std::to_array<std::string_view>({
    "allowlist",
    "auth",
    "avd",
    "avd-dir",
    "avd-display-name",
    "avd-id",
    "avd-name",
    "ca-root",
    "cert",
    "data",
    "discovery-dir",
    "dump-perf-stat-path",
    "encryption-key",
    "file",
    "filename",
    "google-maps-key",
    "grpc-endpoint",
    "http-proxy",
    "icc-profile",
    "jwt-public-key",
    "key",
    "launcher-dir",
    "logcat-output",
    "mac-address",
    "metrics-file-path",
    "metrics-spool-dir",
    "metrics-user-id",
    "passwd",
    "password",
    "path",
    "phone-number",
    "proxy",
    "secret",
    "serialno",
    "snapshot",
    "snapshot-directory",
    "snapshot-name",
    "tls-ca",
    "tls-cer",
    "tls-key",
    "tmp-dir",
    "token",
    "user-id",
    "ws-endpoint",
});
static_assert(std::ranges::is_sorted(kSensitiveKeys));

// Canonicalized (leading '-' stripped, lowercase, '_' mapped to '-') CLI option
// names whose parameter values may contain paths, custom names, keys, or PII.
constexpr auto kSensitiveCliFlags = std::to_array<std::string_view>({
    "acpi-config",
    "adb-path",
    "android-serialno",
    "append",
    "append-userspace-opt",
    "avd",
    "avd-id",
    "bios",
    "cache",
    "cdrom",
    "charmap",
    "check-snapshot-loadable",
    "code-profile",
    "d",
    "data",
    "datadir",
    "dns-server",
    "dtb",
    "dump-audio",
    "encryption-key",
    "fda",
    "fdb",
    "gnss-file-path",
    "google-maps-key",
    "gps",
    "grpc-allowlist",
    "grpc-tls-ca",
    "grpc-tls-cer",
    "grpc-tls-key",
    "hda",
    "hdb",
    "hdc",
    "hdd",
    "http-proxy",
    "icc-profile",
    "id",
    "image",
    "initdata",
    "initrd",
    "kernel",
    "l",
    "loadvm",
    "logcat-output",
    "mac-address",
    "metrics-session-id",
    "metrics-to-file",
    "mtdblock",
    "name",
    "net-socket",
    "net-tap",
    "net-tap-script-down",
    "net-tap-script-up",
    "netsim-args",
    "network-user-mode-options",
    "onion",
    "packet-streamer-endpoint",
    "perf-stat",
    "pflash",
    "phone-number",
    "pidfile",
    "prop",
    "qemu",
    "qemu-top-dir",
    "radio",
    "ramdisk",
    "read-only-snapshot",
    "readconfig",
    "record-session",
    "report-console",
    "save-path",
    "savevm",
    "sd",
    "sdcard",
    "serialno",
    "shell-serial",
    "sim-access-rules-file",
    "skin",
    "skindir",
    "snapshot",
    "snapstorage",
    "spice",
    "stdouterr-file",
    "studio-params",
    "sysdir",
    "system",
    "tcpdump",
    "turncfg",
    "unix-pipe",
    "vendor",
    "virtualscene-poster",
    "vmnet-bridged",
    "vmnet-end-address",
    "vmnet-start-address",
    "vmnet-subnet-mask",
    "vnc",
    "wifi-mac-address",
    "wifi-socket",
    "wifi-tap",
    "wifi-tap-script-down",
    "wifi-tap-script-up",
    "wifi-user-mode-options",
    "writeconfig",
});
static_assert(std::ranges::is_sorted(kSensitiveCliFlags));

constexpr auto kPathExtensions = std::to_array<std::string_view>({
    ".avd",
    ".bin",
    ".cer",
    ".crt",
    ".db",
    ".dll",
    ".dylib",
    ".exe",
    ".img",
    ".ini",
    ".key",
    ".log",
    ".pb",
    ".pem",
    ".qcow2",
    ".txt",
});
static_assert(std::ranges::is_sorted(kPathExtensions));

constexpr auto kNonNameSnapshotWords = std::to_array<std::string_view>({
    "blob",
    "config",
    "corrupted",
    "data",
    "directory",
    "disabled",
    "enabled",
    "error",
    "failed",
    "file",
    "format",
    "header",
    "is",
    "load",
    "not",
    "save",
    "state",
    "version",
});
static_assert(std::ranges::is_sorted(kNonNameSnapshotWords));

// QEMU options whose argument is a comma-separated `key=value` list.
constexpr auto kQemuOptionListFlags = std::to_array<std::string_view>({
    "audiodev",
    "blockdev",
    "chardev",
    "device",
    "drive",
    "fsdev",
    "global",
    "netdev",
    "object",
});
static_assert(std::ranges::is_sorted(kQemuOptionListFlags));

// Normalizes `input` onto a stack buffer (lowercasing ASCII and optionally
// mapping '_' to '-') for O(log N) binary search without heap allocation.
template <size_t N>
bool ContainsNormalizedSorted(const std::array<std::string_view, N>& sorted_table,
                              std::string_view input, bool underscore_to_hyphen) {
    if (input.empty() || input.size() > kMaxNormalizedKeyLen) {
        return false;
    }
    char buf[kMaxNormalizedKeyLen];
    for (size_t i = 0; i < input.size(); ++i) {
        char ch = absl::ascii_tolower(static_cast<unsigned char>(input[i]));
        if (underscore_to_hyphen && ch == '_') {
            ch = '-';
        }
        buf[i] = ch;
    }
    return std::ranges::binary_search(sorted_table, std::string_view(buf, input.size()));
}

bool IsSensitiveCliFlagToken(std::string_view token) {
    if (token.size() < 2 || token[0] != '-') {
        return false;
    }
    token.remove_prefix(1);
    if (!token.empty() && token[0] == '-') {
        token.remove_prefix(1);
    }
    return ContainsNormalizedSorted(kSensitiveCliFlags, token, /*underscore_to_hyphen=*/true);
}

bool IsOptionalArgSensitiveCliFlag(std::string_view token) {
    return absl::EqualsIgnoreCase(token, "-snapshot") ||
           absl::EqualsIgnoreCase(token, "--snapshot");
}

// A bare `key=value` pair is a property, as in structured crash annotations
// (`image=PLAY_STORE_KIND`, `vendor=0x10de`), so CLI flag names only count when
// the key is written as a flag (`-image=...`).
bool IsSensitiveKeyName(std::string_view key, bool written_as_flag) {
    if (ContainsNormalizedSorted(kSensitiveKeys, key, /*underscore_to_hyphen=*/true) ||
        (written_as_flag &&
         ContainsNormalizedSorted(kSensitiveCliFlags, key, /*underscore_to_hyphen=*/true))) {
        return true;
    }
    if (const size_t dot = key.rfind('.'); dot != std::string_view::npos) {
        return ContainsNormalizedSorted(kSensitiveKeys, key.substr(dot + 1),
                                        /*underscore_to_hyphen=*/true);
    }
    return false;
}

// Fast single-pass filter returning false when `message` lacks any character
// or keyword capable of introducing a path, CLI option, key=value pair, URL,
// or contextual AVD/snapshot name.
bool MayContainSanitizableToken(std::string_view message) {
    const char* data = message.data();
    const size_t n = message.size();
    for (size_t i = 0; i < n; ++i) {
        const unsigned char uch = static_cast<unsigned char>(data[i]);
        switch (uch) {
        case '/':
        case '\\':
        case '=':
        case '@':
        case '\'':
        case '"':
            return true;
        case '-':
            if (i + 1 < n) {
                const unsigned char next = static_cast<unsigned char>(data[i + 1]);
                if (next == '-' || ((next | 0x20U) >= 'a' && (next | 0x20U) <= 'z')) {
                    return true;
                }
            }
            break;
        case 'a':
        case 'A':
            if (i + 2 < n && (static_cast<unsigned char>(data[i + 1]) | 0x20U) == 'v' &&
                (static_cast<unsigned char>(data[i + 2]) | 0x20U) == 'd') {
                return true;
            }
            break;
        case 's':
        case 'S':
            if (i + 7 < n && (static_cast<unsigned char>(data[i + 1]) | 0x20U) == 'n' &&
                (static_cast<unsigned char>(data[i + 2]) | 0x20U) == 'a' &&
                (static_cast<unsigned char>(data[i + 3]) | 0x20U) == 'p' &&
                absl::EqualsIgnoreCase(message.substr(i + 4, 4), "shot")) {
                return true;
            }
            break;
        default:
            break;
        }
    }
    return false;
}

bool HasDrivePrefix(std::string_view token) {
    return token.size() >= 3 && absl::ascii_isalpha(static_cast<unsigned char>(token[0])) &&
           token[1] == ':' && (token[2] == '\\' || token[2] == '/');
}

bool StartsLikePath(std::string_view token) {
    if (token.empty() || token == "/dev/null") {
        return false;
    }
    if (token[0] == '/' && token.size() > 1 && token[1] != '/') {
        return true;
    }
    if (token[0] == '~' || token[0] == '.' || token[0] == '\\') {
        if (absl::StartsWith(token, "~/") || absl::StartsWith(token, "~\\") ||
            absl::StartsWith(token, "./") || absl::StartsWith(token, "../") ||
            absl::StartsWith(token, ".\\") || absl::StartsWith(token, "..\\") ||
            absl::StartsWith(token, "\\\\")) {
            return true;
        }
    }
    if ((static_cast<unsigned char>(token[0]) | 0x20U) == 'f' &&
        absl::StartsWithIgnoreCase(token, "file://")) {
        return true;
    }
    return HasDrivePrefix(token);
}

bool MatchIgnoreCaseAt(std::string_view s, size_t pos, std::string_view needle) {
    return pos + needle.size() <= s.size() &&
           absl::EqualsIgnoreCase(s.substr(pos, needle.size()), needle);
}

bool ContainsKnownHostPathMarker(std::string_view token) {
    if (token.size() < 5) {
        return false;
    }
    for (size_t i = 0; i + 4 < token.size(); ++i) {
        const char ch = token[i];
        if (ch == '/' || ch == '\\') {
            const unsigned char next = static_cast<unsigned char>(token[i + 1]) | 0x20U;
            switch (next) {
            case 'u':
                if (MatchIgnoreCaseAt(token, i + 1, "users/") ||
                    MatchIgnoreCaseAt(token, i + 1, "users\\")) {
                    return true;
                }
                break;
            case 'h':
                if (MatchIgnoreCaseAt(token, i + 1, "home/")) {
                    return true;
                }
                break;
            case '.':
                if (MatchIgnoreCaseAt(token, i + 1, ".android/") ||
                    MatchIgnoreCaseAt(token, i + 1, ".android\\")) {
                    return true;
                }
                break;
            case 's':
                if (MatchIgnoreCaseAt(token, i + 1, "snapshots/") ||
                    MatchIgnoreCaseAt(token, i + 1, "snapshots\\")) {
                    return true;
                }
                break;
            case 'a':
                if (MatchIgnoreCaseAt(token, i + 1, "appdata\\")) {
                    return true;
                }
                break;
            default:
                break;
            }
        } else if (ch == '.' && (MatchIgnoreCaseAt(token, i, ".avd/") ||
                                 MatchIgnoreCaseAt(token, i, ".avd\\"))) {
            return true;
        }
    }
    return false;
}

bool HasPathExtension(std::string_view token) {
    const size_t dot = token.rfind('.');
    if (dot == std::string_view::npos) {
        return false;
    }
    return ContainsNormalizedSorted(kPathExtensions, token.substr(dot),
                                    /*underscore_to_hyphen=*/false);
}

bool LooksLikePathContinuation(std::string_view core_token) {
    if (core_token.empty()) {
        return false;
    }
    if (core_token.find_first_of("/\\") != std::string_view::npos) {
        return true;
    }
    return HasPathExtension(core_token);
}

bool HasUrlCredentials(std::string_view token) {
    size_t pos = 0;
    while (true) {
        const size_t scheme_end = token.find("://", pos);
        if (scheme_end == std::string_view::npos) {
            return false;
        }
        const std::string_view rest = token.substr(scheme_end + 3);
        const size_t delim = rest.find_first_of("/?#\t ");
        if (rest.substr(0, delim).contains('@')) {
            return true;
        }
        pos = scheme_end + 3;
    }
}

bool HasWindowsDriveRelativePrefix(std::string_view val) {
    return val.size() >= 2 && absl::ascii_isalpha(static_cast<unsigned char>(val[0])) &&
           val[1] == ':';
}

bool HasUrlSchemePrefix(std::string_view val) {
    const size_t scheme_end = val.find("://");
    if (scheme_end == std::string_view::npos || scheme_end == 0) {
        return false;
    }
    return std::ranges::all_of(val.substr(0, scheme_end), [](unsigned char c) {
        return absl::ascii_isalnum(c) || c == '+' || c == '-' || c == '.';
    });
}

bool StartsLikeArgvPathOrUrl(std::string_view val) {
    return StartsLikePath(val) || val.starts_with("//") || HasWindowsDriveRelativePrefix(val) ||
           HasUrlSchemePrefix(val);
}

bool IsSafeNonPathSlashKey(std::string_view key) {
    return absl::EqualsIgnoreCase(key, "build_fingerprint") ||
           absl::EqualsIgnoreCase(key, "build-fingerprint") ||
           absl::EqualsIgnoreCase(key, "timezone") ||
           absl::EqualsIgnoreCase(key, "host_timezone") ||
           absl::EqualsIgnoreCase(key, "host-timezone");
}

bool IsLeadingWrapper(char ch) {
    return ch == '(' || ch == '[' || ch == '{';
}

bool IsTrailingPunctuation(char ch) {
    return ch == ',' || ch == ';' || ch == ':' || ch == ')' || ch == ']' || ch == '}';
}

struct TokenParts {
    std::string_view prefix;
    std::string_view core;
    std::string_view suffix;
};

TokenParts SplitTokenPunctuation(std::string_view token) {
    size_t start = 0;
    while (start < token.size() && IsLeadingWrapper(token[start])) {
        ++start;
    }
    size_t end = token.size();
    while (end > start && IsTrailingPunctuation(token[end - 1])) {
        --end;
    }
    if (end > start + 1 && token[end - 1] == '.' && token[end - 2] != '.') {
        --end;
    }
    return {
        .prefix = token.substr(0, start),
        .core = token.substr(start, end - start),
        .suffix = token.substr(end),
    };
}

// Returns the position of the first comma that separates QEMU options, or
// npos. QEMU escapes a literal comma inside a value as `,,`.
size_t FindUnescapedComma(std::string_view text) {
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] != ',') {
            continue;
        }
        if (i + 1 < text.size() && text[i + 1] == ',') {
            ++i;
            continue;
        }
        return i;
    }
    return std::string_view::npos;
}

// Splits a QEMU comma-delimited option string (such as
// `avdstart,avd_display_name=Doe,, Jane,snapshot_name=work`) on single commas
// while keeping QEMU's escaped double commas (`,,`) inside a single property.
absl::InlinedVector<std::string_view, 16> SplitQemuCommaOptions(std::string_view input) {
    absl::InlinedVector<std::string_view, 16> segments;
    while (true) {
        const size_t comma = FindUnescapedComma(input);
        segments.push_back(input.substr(0, comma));
        if (comma == std::string_view::npos) {
            return segments;
        }
        input.remove_prefix(comma + 1);
    }
}

bool IsSensitiveValueToken(std::string_view value) {
    if (value.empty()) {
        return false;
    }
    if (value[0] == '@' && value.size() > 1) {
        return true;
    }
    return StartsLikePath(value) || ContainsKnownHostPathMarker(value) || HasUrlCredentials(value);
}

// Appends `segment`, redacting its value when sensitive. Returns the original
// text of the redacted value, or nullopt when the segment was kept.
std::optional<std::string_view> AppendSanitizedSingleKeyValue(std::string_view segment,
                                                              std::string* out,
                                                              bool allow_nested_flag) {
    const size_t eq = segment.find('=');
    if (eq == std::string_view::npos || eq == 0) {
        if (!IsSensitiveValueToken(segment)) {
            absl::StrAppend(out, segment);
            return std::nullopt;
        }
        absl::StrAppend(out, kRedactedPlaceholder);
        return segment;
    }

    std::string_view key = segment.substr(0, eq);
    const bool written_as_flag = key.starts_with('-');
    while (!key.empty() && key[0] == '-') {
        key.remove_prefix(1);
    }
    const std::string_view val = segment.substr(eq + 1);
    if (absl::EqualsIgnoreCase(key, "snapshot") || absl::EqualsIgnoreCase(key, "snapshot_name") ||
        absl::EqualsIgnoreCase(key, "snapshot-name")) {
        if (!val.empty() && val != kDefaultBootSnapshot) {
            absl::StrAppend(out, segment.substr(0, eq + 1), kRedactedPlaceholder);
            return val;
        }
        absl::StrAppend(out, segment);
        return std::nullopt;
    }
    if (IsSensitiveKeyName(key, written_as_flag) || IsSensitiveValueToken(val)) {
        absl::StrAppend(out, segment.substr(0, eq + 1), kRedactedPlaceholder);
        return val;
    }
    if (allow_nested_flag && written_as_flag && val.contains('=') &&
        !StartsLikeArgvPathOrUrl(val)) {
        absl::StrAppend(out, segment.substr(0, eq + 1));
        return AppendSanitizedSingleKeyValue(val, out, /*allow_nested_flag=*/false);
    }
    absl::StrAppend(out, segment);
    return std::nullopt;
}

struct CoreTokenResult {
    // Original text of the token's last value when it was redacted.
    std::optional<std::string_view> redacted_value;
    // The token holds several comma-separated QEMU options.
    bool in_option_list = false;
};

CoreTokenResult AppendSanitizedCoreToken(std::string_view core, std::string* out) {
    if (core.empty()) {
        return {};
    }
    if (StartsLikePath(core) || HasUrlCredentials(core) || (core[0] == '@' && core.size() > 1)) {
        absl::StrAppend(out, kRedactedPlaceholder);
        return {};
    }
    if (core.find('=') != std::string_view::npos) {
        const auto segments = SplitQemuCommaOptions(core);
        CoreTokenResult result{.in_option_list = segments.size() > 1};
        for (size_t i = 0; i < segments.size(); ++i) {
            if (i > 0) {
                out->push_back(',');
            }
            result.redacted_value =
                    AppendSanitizedSingleKeyValue(segments[i], out, /*allow_nested_flag=*/true);
        }
        return result;
    }
    if (ContainsKnownHostPathMarker(core)) {
        absl::StrAppend(out, kRedactedPlaceholder);
        return {};
    }
    absl::StrAppend(out, core);
    return {};
}

std::string_view LastWordBefore(std::string_view prefix) {
    while (!prefix.empty() && (absl::ascii_isspace(static_cast<unsigned char>(prefix.back())) ||
                               prefix.back() == ':' || prefix.back() == '=')) {
        prefix.remove_suffix(1);
    }
    size_t pos = prefix.size();
    while (pos > 0 && !absl::ascii_isspace(static_cast<unsigned char>(prefix[pos - 1])) &&
           prefix[pos - 1] != '(' && prefix[pos - 1] != '[') {
        --pos;
    }
    return prefix.substr(pos);
}

bool PrecedingWordExpectsSensitiveName(std::string_view word, bool had_colon_or_verb,
                                       std::string_view candidate) {
    if (candidate.empty() || candidate == kDefaultBootSnapshot) {
        return false;
    }
    if (IsSensitiveCliFlagToken(word)) {
        return true;
    }
    if (absl::EqualsIgnoreCase(word, "avd")) {
        return true;
    }
    if (absl::EqualsIgnoreCase(word, "snapshot")) {
        return had_colon_or_verb && !ContainsNormalizedSorted(kNonNameSnapshotWords, candidate,
                                                              /*underscore_to_hyphen=*/false);
    }
    return false;
}

struct RawSpan {
    std::string_view whitespace;
    std::string_view text;
    bool is_quoted = false;
};

using SpanList = absl::InlinedVector<RawSpan, 32>;

// An apostrophe right after a letter or digit (`Jane's`, `José's`, `Chris'`)
// is part of the word. After whitespace or punctuation it opens a quote.
bool IsWordApostrophe(std::string_view message, size_t pos, size_t word_start) {
    if (message[pos] != '\'' || pos <= word_start) {
        return false;
    }
    const auto prev = static_cast<unsigned char>(message[pos - 1]);
    return absl::ascii_isalnum(prev) || prev >= 0x80;
}

// Partitions `message` into alternating leading-whitespace + token spans
// without copying characters. Three non-trivial lexical rules are handled here
// so downstream token classification stays single-pass:
//   1. Quoted spans (`'...'` or `"..."`, bounded by `\n` so an unmatched quote
//      cannot swallow subsequent log lines) stay intact together with any
//      immediate trailing punctuation (`':`, `',`), allowing `SanitizeQuotedSpan`
//      to inspect either the whole quoted name (`AVD 'My Phone'`) or embedded
//      CLI fragments (`Ignoring '-logcat-output /Users/Jane Doe/out.txt':`).
//   2. Unquoted QEMU `-device` option lists escape literal commas as `,,`,
//      which frequently precede spaces inside user display names or paths
//      (e.g., `avd_display_name=Doe,, Jane,avd_dir=/home/Doe,, Jane/...`).
//      When `saw_equals` is true on the current token, a space immediately
//      following `,,` is kept inside the same option token instead of splitting.
//   3. Trailing whitespace at the end of `message` (such as a final `\n` in
//      `CRUMB(kQemu)`) is preserved as a terminal empty-text span so line
//      structure is reproduced verbatim.
SpanList TokenizePreservingQuotes(std::string_view message) {
    SpanList spans;
    size_t i = 0;
    while (i < message.size()) {
        const size_t ws_start = i;
        while (i < message.size() && absl::ascii_isspace(static_cast<unsigned char>(message[i]))) {
            ++i;
        }
        const std::string_view ws = message.substr(ws_start, i - ws_start);
        if (i >= message.size()) {
            if (!ws.empty()) {
                spans.push_back({.whitespace = ws, .text = {}, .is_quoted = false});
            }
            break;
        }
        if (message[i] == '\'' || message[i] == '"') {
            const char quote = message[i];
            const size_t start = i++;
            while (i < message.size() && message[i] != quote && message[i] != '\n') {
                ++i;
            }
            if (i < message.size() && message[i] == quote) {
                ++i;
            }
            while (i < message.size() && IsTrailingPunctuation(message[i])) {
                ++i;
            }
            spans.push_back({.whitespace = ws,
                             .text = message.substr(start, i - start),
                             .is_quoted = true});
            continue;
        }

        const size_t start = i;
        bool saw_equals = false;
        while (i < message.size() &&
               ((message[i] != '\'' && message[i] != '"') || IsWordApostrophe(message, i, start))) {
            if (message[i] == '=') {
                saw_equals = true;
            }
            if (absl::ascii_isspace(static_cast<unsigned char>(message[i]))) {
                if (saw_equals && message[i] == ' ' && i >= start + 2 && message[i - 1] == ',' &&
                    message[i - 2] == ',') {
                    ++i;
                    continue;
                }
                break;
            }
            ++i;
        }
        spans.push_back(
                {.whitespace = ws, .text = message.substr(start, i - start), .is_quoted = false});
    }
    return spans;
}

// Coalesces unquoted host paths that contain spaces across adjacent tokens
// (for example, `/Users/Jane Doe/.android/avd/My Phone.avd/snapshots/work snap/renderer`
// or `C:\Users\Jörg Müller\AppData\Local\Android\staging:`). Bounded lookahead
// (`kMaxSpacedPathLookaheadTokens`) checks whether a subsequent token on the
// same line before any clause delimiter (`:`, `;`) resumes path separators or
// ends in a known file/AVD extension, avoiding false redaction of ordinary
// prose words that follow a path (`Cannot open /tmp/a.img for reading`).
size_t CountSpacedPathContinuation(const SpanList& spans, size_t start_idx) {
    size_t consumed = 0;
    size_t probe = start_idx + 1;
    while (probe < spans.size()) {
        if (spans[probe].whitespace.find('\n') != std::string_view::npos) {
            break;
        }
        const std::string_view prev_text = spans[start_idx + consumed].text;
        if (!prev_text.empty() && (prev_text.back() == ':' || prev_text.back() == ';')) {
            break;
        }

        size_t match_offset = 0;
        bool found_continuation = false;
        const size_t max_offset = std::min(kMaxSpacedPathLookaheadTokens, spans.size() - probe);
        for (size_t offset = 0; offset < max_offset; ++offset) {
            const RawSpan& cand = spans[probe + offset];
            if (cand.is_quoted || cand.whitespace.find('\n') != std::string_view::npos) {
                break;
            }
            const TokenParts parts = SplitTokenPunctuation(cand.text);
            if (LooksLikePathContinuation(parts.core)) {
                match_offset = offset;
                found_continuation = true;
                break;
            }
            if (!parts.suffix.empty()) {
                break;
            }
        }
        if (!found_continuation) {
            break;
        }
        consumed += match_offset + 1;
        probe = start_idx + consumed + 1;
    }
    return consumed;
}

// True for a word that starts a new CLI flag (`-no-window`, `--port`).
bool LooksLikeCliFlag(std::string_view word) {
    return word.size() >= 2 && word[0] == '-' &&
           (word[1] == '-' || absl::ascii_isalpha(static_cast<unsigned char>(word[1])));
}

// True when the word before `idx` on the same line is a QEMU option-list flag
// such as `-drive`, whose argument is an option list even without commas.
bool FollowsQemuOptionListFlag(const SpanList& spans, size_t idx) {
    if (idx == 0 || spans[idx].whitespace.find('\n') != std::string_view::npos ||
        spans[idx - 1].is_quoted) {
        return false;
    }
    std::string_view flag = SplitTokenPunctuation(spans[idx - 1].text).core;
    if (!LooksLikeCliFlag(flag)) {
        return false;
    }
    flag.remove_prefix(flag[1] == '-' ? 2 : 1);
    return ContainsNormalizedSorted(kQemuOptionListFlags, flag, /*underscore_to_hyphen=*/false);
}

// Returns where a QEMU option value ends inside `text`: at an option comma, at
// a closing bracket without an opener in the value (`*open_brackets` counts
// those), or at trailing `:` or `;`. Returns npos when the value may go on.
size_t FindValueEnd(std::string_view text, int* open_brackets) {
    for (size_t i = 0; i < text.size(); ++i) {
        switch (text[i]) {
        case ',':
            if (i + 1 < text.size() && text[i + 1] == ',') {
                ++i;  // `,,` is an escaped comma inside the value.
                break;
            }
            return i;
        case '(':
        case '[':
        case '{':
            ++*open_brackets;
            break;
        case ')':
        case ']':
        case '}':
            if (*open_brackets == 0) {
                return i;
            }
            --*open_brackets;
            break;
        case ':':
        case ';':
            if (text.find_first_not_of(":;", i) == std::string_view::npos) {
                return i;
            }
            break;
        default:
            break;
        }
    }
    return std::string_view::npos;
}

struct ValueContinuation {
    size_t words = 0;       // Following words that hold part of the value.
    std::string_view rest;  // What follows the value in the last of those words.
};

// EscapeQemuOptionValue() only doubles commas, so a value such as
// `avd_display_name=Jane Doe (Work)` reaches logs split into words. Finds the
// words after `start_idx` that still belong to it, given the brackets it left
// open. The value also stops before a flag, quote, `key=` word or line break.
ValueContinuation FindValueContinuation(const SpanList& spans, size_t start_idx,
                                        int open_brackets) {
    ValueContinuation result;
    for (size_t probe = start_idx + 1; probe < spans.size(); ++probe) {
        const RawSpan& cand = spans[probe];
        if (cand.text.empty() || cand.is_quoted || LooksLikeCliFlag(cand.text) ||
            cand.whitespace.find('\n') != std::string_view::npos) {
            break;
        }
        const size_t end = FindValueEnd(cand.text, &open_brackets);
        if (cand.text.substr(0, end).find('=') != std::string_view::npos) {
            break;
        }
        ++result.words;
        if (end != std::string_view::npos) {
            result.rest = cand.text.substr(end);
            break;
        }
    }
    return result;
}

// True when `rest`, the text after a value, goes on with a `key=value` option.
bool ResumesWithKeyValue(std::string_view rest) {
    const size_t comma = FindUnescapedComma(rest);
    if (comma == std::string_view::npos) {
        return false;
    }
    const std::string_view next = rest.substr(comma + 1);
    return next.substr(0, FindUnescapedComma(next)).find('=') != std::string_view::npos;
}

// Outside option lists, prose after `key=value` is kept, but a redacted path
// value still takes its spaced segments (`file=/srv/Jane Doe/disks/a.img`).
// Returns how many spans were consumed and updates `*suffix`.
size_t CountSpacedPathValue(const SpanList& spans, size_t idx, std::string_view value,
                            std::string_view* suffix) {
    if (!StartsLikePath(value)) {
        return 0;
    }
    const size_t extra = CountSpacedPathContinuation(spans, idx);
    if (extra > 0) {
        *suffix = SplitTokenPunctuation(spans[idx + extra].text).suffix;
    }
    return extra;
}

// Appends one unquoted word. When it ends in a redacted QEMU option value that
// goes on into the next words, those words are redacted with it. Returns how
// many of the following spans were consumed.
size_t AppendSanitizedOptionWord(const SpanList& spans, size_t idx, const TokenParts& parts,
                                 std::string* out) {
    absl::StrAppend(out, parts.prefix);
    CoreTokenResult result = AppendSanitizedCoreToken(parts.core, out);
    result.in_option_list = result.in_option_list || FollowsQemuOptionListFlag(spans, idx);
    std::string_view suffix = parts.suffix;
    size_t consumed = 0;
    while (result.redacted_value.has_value()) {
        int open_brackets = 0;
        if (FindValueEnd(*result.redacted_value, &open_brackets) != std::string_view::npos ||
            FindValueEnd(suffix, &open_brackets) != std::string_view::npos) {
            break;  // The value ends inside this word.
        }
        const ValueContinuation cont = FindValueContinuation(spans, idx + consumed, open_brackets);
        if (cont.words == 0 || !(result.in_option_list || ResumesWithKeyValue(cont.rest))) {
            if (!result.in_option_list) {
                consumed += CountSpacedPathValue(spans, idx + consumed, *result.redacted_value,
                                                 &suffix);
            }
            break;
        }
        consumed += cont.words;
        // Keep the closing bracket or clause punctuation that ended the value.
        const size_t options_at = FindUnescapedComma(cont.rest);
        absl::StrAppend(out, cont.rest.substr(0, options_at));
        suffix = {};
        if (options_at == std::string_view::npos) {
            break;
        }
        // More options follow the comma.
        const TokenParts more = SplitTokenPunctuation(cont.rest.substr(options_at + 1));
        absl::StrAppend(out, ",", more.prefix);
        result = AppendSanitizedCoreToken(more.core, out);
        result.in_option_list = true;
        suffix = more.suffix;
    }
    absl::StrAppend(out, suffix);
    return consumed;
}

void AppendSanitizedQuotedSpan(std::string_view span_text, std::string* out) {
    const char quote = span_text.front();
    const size_t close_pos = span_text.find(quote, 1);
    if (close_pos == std::string_view::npos) {
        out->push_back(quote);
        absl::StrAppend(out, SanitizeLogMessageForCrashAnnotation(span_text.substr(1)));
        return;
    }
    const std::string_view inner = span_text.substr(1, close_pos - 1);
    const std::string_view trailing = span_text.substr(close_pos + 1);
    const std::string_view prev_word = LastWordBefore(*out);

    if (PrecedingWordExpectsSensitiveName(prev_word, /*had_colon_or_verb=*/true, inner) ||
        StartsLikePath(inner) || HasUrlCredentials(inner)) {
        absl::StrAppend(out, std::string_view(&quote, 1), kRedactedPlaceholder,
                        std::string_view(&quote, 1), trailing);
        return;
    }
    const std::string inner_sanitized = SanitizeLogMessageForCrashAnnotation(inner);
    absl::StrAppend(out, std::string_view(&quote, 1), inner_sanitized, std::string_view(&quote, 1),
                    trailing);
}

}  // namespace

std::string SanitizeLogMessageForCrashAnnotation(std::string_view message) {
    if (message.empty() || !MayContainSanitizableToken(message)) {
        return std::string(message);
    }

    const SpanList spans = TokenizePreservingQuotes(message);
    std::string out;
    out.reserve(message.size());

    bool redact_next_flag_arg = false;
    bool redact_next_flag_optional = false;
    bool snapshot_action_context = false;

    for (size_t i = 0; i < spans.size(); ++i) {
        const RawSpan& span = spans[i];
        absl::StrAppend(&out, span.whitespace);
        if (span.text.empty()) {
            continue;
        }

        if (span.is_quoted) {
            if (redact_next_flag_arg) {
                const char quote = span.text.front();
                const size_t close_pos = span.text.find(quote, 1);
                const std::string_view trailing =
                        close_pos == std::string_view::npos ? "" : span.text.substr(close_pos + 1);
                absl::StrAppend(&out, std::string_view(&quote, 1), kRedactedPlaceholder,
                                std::string_view(&quote, 1), trailing);
                redact_next_flag_arg = false;
                redact_next_flag_optional = false;
                continue;
            }
            AppendSanitizedQuotedSpan(span.text, &out);
            continue;
        }

        const TokenParts parts = SplitTokenPunctuation(span.text);
        if (redact_next_flag_arg) {
            const bool optional_arg = redact_next_flag_optional;
            redact_next_flag_arg = false;
            redact_next_flag_optional = false;
            const size_t eq = parts.core.find('=');
            const std::string_view flag_prefix = (eq != std::string_view::npos && eq > 0)
                                                         ? parts.core.substr(0, eq)
                                                         : parts.core;
            const bool yield_to_flag = LooksLikeCliFlag(flag_prefix) &&
                                       (optional_arg || IsSensitiveCliFlagToken(flag_prefix));
            if (!parts.core.empty() && !yield_to_flag && parts.core != kDefaultBootSnapshot) {
                const size_t extra =
                        StartsLikePath(parts.core) ? CountSpacedPathContinuation(spans, i) : 0;
                const TokenParts end_parts = SplitTokenPunctuation(spans[i + extra].text);
                absl::StrAppend(&out, parts.prefix, kRedactedPlaceholder, end_parts.suffix);
                i += extra;
                continue;
            }
        }

        if (absl::EqualsIgnoreCase(parts.core, "-qemu") ||
            absl::EqualsIgnoreCase(parts.core, "--qemu")) {
            absl::StrAppend(&out, parts.prefix, parts.core, parts.suffix);
            if (i + 1 < spans.size() &&
                spans[i + 1].whitespace.find('\n') == std::string_view::npos) {
                absl::StrAppend(&out, " ", kRedactedPlaceholder);
                while (i + 1 < spans.size() &&
                       spans[i + 1].whitespace.find('\n') == std::string_view::npos) {
                    ++i;
                }
            }
            continue;
        }

        if (IsSensitiveCliFlagToken(parts.core)) {
            absl::StrAppend(&out, parts.prefix, parts.core, parts.suffix);
            redact_next_flag_arg = true;
            redact_next_flag_optional = IsOptionalArgSensitiveCliFlag(parts.core);
            continue;
        }

        const std::string_view prev_word = LastWordBefore(out);
        const bool prev_had_colon =
                i > 0 && !spans[i - 1].text.empty() && spans[i - 1].text.back() == ':';
        if (!LooksLikeCliFlag(parts.core) &&
            PrecedingWordExpectsSensitiveName(prev_word, prev_had_colon || snapshot_action_context,
                                              parts.core)) {
            absl::StrAppend(&out, parts.prefix, kRedactedPlaceholder, parts.suffix);
            snapshot_action_context = false;
            continue;
        }

        if (absl::EqualsIgnoreCase(parts.core, "load") ||
            absl::EqualsIgnoreCase(parts.core, "save") ||
            absl::EqualsIgnoreCase(parts.core, "delete") ||
            absl::EqualsIgnoreCase(parts.core, "loading") ||
            absl::EqualsIgnoreCase(parts.core, "saving") ||
            absl::EqualsIgnoreCase(parts.core, "restoring")) {
            snapshot_action_context = true;
        } else if (!absl::EqualsIgnoreCase(parts.core, "snapshot")) {
            snapshot_action_context = false;
        }

        if (StartsLikePath(parts.core) || (parts.core.find('=') == std::string_view::npos &&
                                           ContainsKnownHostPathMarker(parts.core))) {
            const size_t extra = CountSpacedPathContinuation(spans, i);
            const TokenParts end_parts = SplitTokenPunctuation(spans[i + extra].text);
            absl::StrAppend(&out, parts.prefix, kRedactedPlaceholder, end_parts.suffix);
            i += extra;
            continue;
        }

        i += AppendSanitizedOptionWord(spans, i, parts, &out);
    }

    return out;
}

namespace {

bool LooksLikeArgvFlag(std::string_view arg) {
    return arg.size() >= 2 && arg[0] == '-' &&
           !absl::ascii_isdigit(static_cast<unsigned char>(arg[1])) && !arg.contains(',') &&
           std::ranges::none_of(arg, [](unsigned char c) { return absl::ascii_isspace(c); });
}

bool LooksLikeArgvFilesystemPath(std::string_view val) {
    if (val.empty() || val == "/dev/null" || val == "stdio") {
        return false;
    }
    const bool attached_short_flag_drive =
            val.size() >= 4 && val[0] == '-' &&
            absl::ascii_isalpha(static_cast<unsigned char>(val[1])) &&
            HasWindowsDriveRelativePrefix(val.substr(2));
    return HasWindowsDriveRelativePrefix(val) || attached_short_flag_drive || val.contains('/') ||
           val.contains('\\');
}

bool LooksLikeNestedArgvOption(std::string_view key, std::string_view val) {
    if (StartsLikeArgvPathOrUrl(val)) {
        return false;
    }
    const size_t inner_eq = val.find('=');
    if (inner_eq == std::string_view::npos) {
        return false;
    }
    const std::string_view inner_key = val.substr(0, inner_eq);
    if (LooksLikeArgvFilesystemPath(inner_key)) {
        return false;
    }
    return val.contains(',') || !LooksLikeArgvFilesystemPath(val.substr(inner_eq + 1)) ||
           IsSensitiveKeyName(inner_key, /*written_as_flag=*/false) ||
           ContainsNormalizedSorted(kQemuOptionListFlags, key, /*underscore_to_hyphen=*/false) ||
           absl::EqualsIgnoreCase(key, "vmodule");
}

std::string_view ExtractArgv0Basename(std::string_view path) {
    const size_t sep = path.find_last_of("/\\");
    return sep == std::string_view::npos ? path : path.substr(sep + 1);
}

std::string SanitizeArgvCommaBundle(std::string_view bundle);

std::string SanitizeArgvToken(std::string_view token, bool is_top_level) {
    if (token.empty()) {
        return "";
    }
    if (token.starts_with('@') && token.size() > 1) {
        return std::string(kRedactedPlaceholder);
    }

    const size_t eq = token.find('=');
    const std::string_view flag_prefix =
            (eq != std::string_view::npos && eq > 0) ? token.substr(0, eq) : token;
    const bool is_flag = is_top_level && LooksLikeArgvFlag(flag_prefix);
    if (is_top_level && !is_flag && token.contains(',') && token.contains('=')) {
        return SanitizeArgvCommaBundle(token);
    }
    if (LooksLikeArgvFilesystemPath(flag_prefix) || HasUrlCredentials(flag_prefix)) {
        return std::string(kRedactedPlaceholder);
    }

    if (eq != std::string_view::npos && eq > 0) {
        const std::string_view raw_key = token.substr(0, eq);
        std::string_view key = raw_key;
        while (key.starts_with('-')) {
            key.remove_prefix(1);
        }
        const std::string_view val = token.substr(eq + 1);
        if (absl::EqualsIgnoreCase(key, "snapshot") ||
            absl::EqualsIgnoreCase(key, "snapshot_name") ||
            absl::EqualsIgnoreCase(key, "snapshot-name")) {
            if (!val.empty() && val != kDefaultBootSnapshot) {
                return absl::StrCat(raw_key, "=", kRedactedPlaceholder);
            }
            return std::string(token);
        }
        const bool redact_key = IsSensitiveKeyName(key, /*written_as_flag=*/is_flag);
        if (redact_key || HasUrlCredentials(val) || (val.starts_with('@') && val.size() > 1)) {
            return absl::StrCat(raw_key, "=", kRedactedPlaceholder);
        }
        if (is_flag && LooksLikeNestedArgvOption(key, val)) {
            return absl::StrCat(raw_key, "=", SanitizeArgvCommaBundle(val));
        }
        if (LooksLikeArgvFilesystemPath(val) &&
            !(IsSafeNonPathSlashKey(key) && !val.contains('\\') && !StartsLikeArgvPathOrUrl(val) &&
              !ContainsKnownHostPathMarker(val))) {
            return absl::StrCat(raw_key, "=", kRedactedPlaceholder);
        }
        return std::string(token);
    }

    return std::string(token);
}

std::string SanitizeArgvCommaBundle(std::string_view bundle) {
    const auto subtokens = SplitQemuCommaOptions(bundle);
    std::string rebuilt;
    rebuilt.reserve(bundle.size());
    for (size_t i = 0; i < subtokens.size(); ++i) {
        if (i > 0) {
            rebuilt.push_back(',');
        }
        absl::StrAppend(&rebuilt, SanitizeArgvToken(subtokens[i], /*is_top_level=*/false));
    }
    return rebuilt;
}

}  // namespace

std::string SanitizeCommandLineForCrashAnnotation(std::span<const std::string_view> args) {
    if (args.empty()) {
        return "";
    }

    std::string result(ExtractArgv0Basename(args[0]));
    // True when the previous token was a space-separated sensitive flag
    // (e.g. `-avd`, `-snapshot`, `-google-maps-key`) whose value is the next
    // argv token and should be redacted.
    bool redact_next = false;
    // True when that preceding sensitive flag takes an optional argument
    // (e.g. `-snapshot`), so a following non-sensitive flag like `-no-window`
    // starts a new flag rather than being consumed as its value.
    bool redact_next_optional = false;
    for (size_t i = 1; i < args.size(); ++i) {
        const std::string_view arg = args[i];
        if (!result.empty()) {
            result.push_back(' ');
        }
        if (redact_next) {
            const bool optional_arg = redact_next_optional;
            redact_next = false;
            redact_next_optional = false;
            const size_t eq = arg.find('=');
            const std::string_view arg_prefix =
                    (eq != std::string_view::npos && eq > 0) ? arg.substr(0, eq) : arg;
            const bool yield_to_flag = LooksLikeArgvFlag(arg_prefix) &&
                                       (optional_arg || IsSensitiveCliFlagToken(arg_prefix));
            if (!yield_to_flag) {
                absl::StrAppend(&result, arg == kDefaultBootSnapshot ? arg : kRedactedPlaceholder);
                continue;
            }
        }
        if (absl::EqualsIgnoreCase(arg, "-qemu") || absl::EqualsIgnoreCase(arg, "--qemu")) {
            absl::StrAppend(&result, arg);
            if (i + 1 < args.size()) {
                absl::StrAppend(&result, " ", kRedactedPlaceholder);
            }
            break;
        }
        if (LooksLikeArgvFlag(arg) && !arg.contains('=') && IsSensitiveCliFlagToken(arg)) {
            absl::StrAppend(&result, arg);
            redact_next = true;
            redact_next_optional = IsOptionalArgSensitiveCliFlag(arg);
            continue;
        }
        absl::StrAppend(&result, SanitizeArgvToken(arg, /*is_top_level=*/true));
    }
    return result;
}

namespace internal {

std::vector<std::string_view> ArgvToStringViews(int argc, const char* const* argv) {
    if (argc <= 0 || argv == nullptr) {
        return {};
    }
    std::vector<std::string_view> views;
    views.reserve(static_cast<size_t>(argc));
    // Preserve slot 0 for argv[0] even when nullptr so argv[1] is never
    // promoted into the executable-basename slot and skipped by flag checks.
    views.emplace_back(argv[0] != nullptr ? argv[0] : "");
    for (int i = 1; i < argc; ++i) {
        if (argv[i] != nullptr) {
            views.emplace_back(argv[i]);
        }
    }
    return views;
}

}  // namespace internal

std::string SanitizeCommandLineForCrashAnnotation(int argc, const char* const* argv) {
    return SanitizeCommandLineForCrashAnnotation(internal::ArgvToStringViews(argc, argv));
}

}  // namespace android::crashreport
