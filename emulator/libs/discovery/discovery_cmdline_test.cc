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

#include "goldfish/discovery/discovery_cmdline.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cctype>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/str_format.h"

#include "android/base/testing/test_temp_dir.h"
#include "android/goldfish/ini_file.h"
#include "android/process/process.h"
#include "android/status/status_matcher_macros.h"
#include "goldfish/discovery/emulator_advertisement.h"

namespace goldfish::discovery {
namespace {

using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::testing::ElementsAre;
using ::testing::IsEmpty;

// Mirrors Android Studio's RunningEmulatorCatalog / CommandLineDecoder.kt
// decodeCommandLine() so tests verify exact wire compatibility.
std::vector<std::string> DecodeStudioCommandLine(std::string_view command_line) {
    while (!command_line.empty() &&
           std::isspace(static_cast<unsigned char>(command_line.front())) != 0) {
        command_line.remove_prefix(1);
    }
    std::vector<std::string> args;
    std::string current;
    bool inside_argument = false;
    bool quoted = false;
    bool escaped = false;
    for (const char c : command_line) {
        const bool is_ws = std::isspace(static_cast<unsigned char>(c)) != 0;
        if (inside_argument) {
            if (escaped) {
                current.push_back(c);
                escaped = false;
            } else if ((quoted && c == '"') || (!quoted && is_ws)) {
                args.push_back(current);
                current.clear();
                inside_argument = false;
                quoted = false;
            } else if (c == '\\') {
                escaped = true;
            } else {
                current.push_back(c);
            }
        } else if (!is_ws) {
            inside_argument = true;
            if (c == '"') {
                quoted = true;
            } else if (c == '\\') {
                escaped = true;
            } else {
                current.push_back(c);
            }
        }
    }
    if (!current.empty()) {
        args.push_back(current);
    }
    return args;
}

TEST(DiscoveryCmdlineTest, EncodeAndDecodeCmdlineTagsRoundTripLosslessly) {
    EXPECT_EQ(EncodeCmdlineTags({}), "");
    EXPECT_THAT(DecodeCmdlineTags(""), IsOkAndHolds(IsEmpty()));

    EXPECT_EQ(EncodeCmdlineTags({""}), "|");
    EXPECT_THAT(DecodeCmdlineTags("|"), IsOkAndHolds(ElementsAre("")));

    EXPECT_EQ(EncodeCmdlineTags({"", ""}), "||");
    EXPECT_THAT(DecodeCmdlineTags("||"), IsOkAndHolds(ElementsAre("", "")));

    EXPECT_EQ(EncodeCmdlineTags({"Studio"}), "|U3R1ZGlv");
    EXPECT_THAT(DecodeCmdlineTags("|U3R1ZGlv"), IsOkAndHolds(ElementsAre("Studio")));

    EXPECT_EQ(EncodeCmdlineTags({"Studio", "experimental"}), "|U3R1ZGlv|ZXhwZXJpbWVudGFs");
    EXPECT_THAT(DecodeCmdlineTags("|U3R1ZGlv|ZXhwZXJpbWVudGFs"),
                IsOkAndHolds(ElementsAre("Studio", "experimental")));

    const std::vector<std::string_view> special_tags = {
        "Studio",         "",          "Studio Canary",   R"(a|b%20,c="d"\e.f:g;h)",
        "line1\r\nline2", "测试_🚀_é", "-qt-hide-window",
    };
    const std::string encoded = EncodeCmdlineTags(special_tags);
    for (const char ch : encoded) {
        const bool safe_wire_char = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                                    (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' || ch == '|';
        EXPECT_TRUE(safe_wire_char) << "unexpected wire char in: " << encoded;
    }
    EXPECT_THAT(DecodeCmdlineTags(encoded),
                IsOkAndHolds(ElementsAre("Studio", "", "Studio Canary", R"(a|b%20,c="d"\e.f:g;h)",
                                         "line1\r\nline2", "测试_🚀_é", "-qt-hide-window")));
}

TEST(DiscoveryCmdlineTest, DecodeCmdlineTagsRejectsMalformedInputs) {
    for (const std::string_view bad :
         {"Studio", "a|b", "|!", "|A", "|ab+cd", "|ab/cd", "|U3R1ZGlv|!"}) {
        EXPECT_THAT(DecodeCmdlineTags(bad), StatusIs(absl::StatusCode::kInvalidArgument)) << bad;
    }
}

TEST(DiscoveryCmdlineTest, QuoteDiscoveryCmdlineArgHandlesEmptyAndEscaping) {
    EXPECT_EQ(QuoteDiscoveryCmdlineArg(""), "\"\"");
    EXPECT_EQ(QuoteDiscoveryCmdlineArg("Studio"), "\"Studio\"");
    EXPECT_EQ(QuoteDiscoveryCmdlineArg(R"(a"b\c)"), R"("a\"b\\c")");
    EXPECT_EQ(QuoteDiscoveryCmdlineArg("line1\r\nline2\nline3\r"),
              R"("line1\\r\\nline2\\nline3\\r")");
}

TEST(DiscoveryCmdlineTest, DefaultsIncludeDummyWithoutTagOrOptionalFlags) {
    const std::string cmdline = BuildDiscoveryCmdline({});
    EXPECT_EQ(cmdline, "\"qemu-system-x86_64\" \"@dummy\"");
    EXPECT_THAT(DecodeStudioCommandLine(cmdline), ElementsAre("qemu-system-x86_64", "@dummy"));
}

TEST(DiscoveryCmdlineTest, PreservesQtHideWindowAndGrpcUseTokenWithoutTag) {
    const std::string embedded_only = BuildDiscoveryCmdline({.enable_embedded = true});
    EXPECT_EQ(embedded_only, "\"qemu-system-x86_64\" \"@dummy\" \"-qt-hide-window\"");
    EXPECT_THAT(DecodeStudioCommandLine(embedded_only),
                ElementsAre("qemu-system-x86_64", "@dummy", "-qt-hide-window"));

    const std::string token_only = BuildDiscoveryCmdline({.use_token = true});
    EXPECT_EQ(token_only, "\"qemu-system-x86_64\" \"@dummy\" \"-grpc-use-token\"");
    EXPECT_THAT(DecodeStudioCommandLine(token_only),
                ElementsAre("qemu-system-x86_64", "@dummy", "-grpc-use-token"));

    const std::string both = BuildDiscoveryCmdline({
        .enable_embedded = true,
        .use_token = true,
    });
    EXPECT_EQ(both, "\"qemu-system-x86_64\" \"@dummy\" \"-qt-hide-window\" \"-grpc-use-token\"");
    EXPECT_THAT(DecodeStudioCommandLine(both),
                ElementsAre("qemu-system-x86_64", "@dummy", "-qt-hide-window", "-grpc-use-token"));
}

TEST(DiscoveryCmdlineTest, AppendsSingleAndRepeatedTagsInOrderWhileKeepingDummyMarker) {
    const std::string single = BuildDiscoveryCmdline({.cmdline_tags = {"Studio"}});
    EXPECT_EQ(single, "\"qemu-system-x86_64\" \"@dummy\" \"-tag\" \"Studio\"");
    EXPECT_THAT(DecodeStudioCommandLine(single),
                ElementsAre("qemu-system-x86_64", "@dummy", "-tag", "Studio"));

    const std::string repeated =
            BuildDiscoveryCmdline({.cmdline_tags = {"Studio", "experimental"}});
    EXPECT_EQ(repeated,
              "\"qemu-system-x86_64\" \"@dummy\" \"-tag\" \"Studio\" \"-tag\" \"experimental\"");
    EXPECT_THAT(
            DecodeStudioCommandLine(repeated),
            ElementsAre("qemu-system-x86_64", "@dummy", "-tag", "Studio", "-tag", "experimental"));

    const std::string combined = BuildDiscoveryCmdline({
        .enable_embedded = true,
        .use_token = true,
        .cmdline_tags = {"Studio", "experimental"},
    });
    EXPECT_EQ(combined,
              "\"qemu-system-x86_64\" \"@dummy\" \"-qt-hide-window\" \"-grpc-use-token\" "
              "\"-tag\" \"Studio\" \"-tag\" \"experimental\"");
    EXPECT_THAT(DecodeStudioCommandLine(combined),
                ElementsAre("qemu-system-x86_64", "@dummy", "-qt-hide-window", "-grpc-use-token",
                            "-tag", "Studio", "-tag", "experimental"));
}

TEST(DiscoveryCmdlineTest, HandlesEmptyTagAndSpecialCharacters) {
    const std::string empty_tag = BuildDiscoveryCmdline({.cmdline_tags = {""}});
    EXPECT_EQ(empty_tag, "\"qemu-system-x86_64\" \"@dummy\" \"-tag\" \"\"");
    EXPECT_THAT(DecodeStudioCommandLine(empty_tag),
                ElementsAre("qemu-system-x86_64", "@dummy", "-tag", ""));

    const std::string empty_between =
            BuildDiscoveryCmdline({.cmdline_tags = {"Studio", "", "experimental"}});
    EXPECT_EQ(empty_between,
              "\"qemu-system-x86_64\" \"@dummy\" \"-tag\" \"Studio\" \"-tag\" \"\" \"-tag\" "
              "\"experimental\"");
    EXPECT_THAT(DecodeStudioCommandLine(empty_between),
                ElementsAre("qemu-system-x86_64", "@dummy", "-tag", "Studio", "-tag", "", "-tag",
                            "experimental"));

    // Each tag value stays one quoted token after "-tag", even with spaces, quotes, backslashes,
    // or flag-like text.
    const std::vector<std::string> round_trip_tags = {
        "Studio Canary",
        " padded ",
        "say \"hi\"",
        R"(C:\Users\dev\)",
        R"(mixed \"quote\" and \\slash)",
        "a,b=c;d:e",
        "测试_🚀_é",
        "-qt-hide-window",
        "@dummy",
    };
    for (const std::string& tag : round_trip_tags) {
        const std::string cmdline = BuildDiscoveryCmdline({.cmdline_tags = {tag}});
        EXPECT_THAT(DecodeStudioCommandLine(cmdline),
                    ElementsAre("qemu-system-x86_64", "@dummy", "-tag", tag))
                << tag;
    }
}

TEST(DiscoveryCmdlineTest, SanitizesNewlinesAndPreservesDiscoveryIniIntegrity) {
    const std::string malicious_tag = "Studio\ngrpc.port=9999\r\navd.id=injected\rnext";
    const std::string cmdline = BuildDiscoveryCmdline({
        .enable_embedded = false,
        .use_token = true,
        .cmdline_tags = {"Studio", malicious_tag},
    });
    EXPECT_EQ(cmdline.find('\n'), std::string::npos);
    EXPECT_EQ(cmdline.find('\r'), std::string::npos);
    EXPECT_THAT(DecodeStudioCommandLine(cmdline),
                ElementsAre("qemu-system-x86_64", "@dummy", "-grpc-use-token", "-tag", "Studio",
                            "-tag", R"(Studio\ngrpc.port=9999\r\navd.id=injected\rnext)"));

    android::base::TestTempDir temp_dir("DiscoveryCmdlineIni");
    auto advertiser = EmulatorAdvertisement::Create(
            temp_dir.Path(),
            [](const std::filesystem::path&, const std::filesystem::path&) { return true; });
    ASSERT_OK(advertiser);
    const EmulatorProperties props = {
        {"grpc.port", "8554"},
        {"avd.id", "Pixel_9"},
        {"cmdline", cmdline},
    };
    ASSERT_OK((*advertiser)->Write(props));

    const std::filesystem::path discovery_file =
            temp_dir.Path() / absl::StrFormat("pid_%d.ini", android::base::Process::Me()->pid());
    android::goldfish::IniFile ini(discovery_file);
    ASSERT_TRUE(ini.Read());
    EXPECT_EQ(ini.GetString("grpc.port", ""), "8554");
    EXPECT_EQ(ini.GetString("avd.id", ""), "Pixel_9");
    EXPECT_EQ(ini.GetString("cmdline", ""), cmdline);
}

}  // namespace
}  // namespace goldfish::discovery
