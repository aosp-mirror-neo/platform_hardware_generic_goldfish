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

#include "emulator/crashreport/tool/formatter.h"

#include <gtest/gtest.h>

#include <string>

#include "absl/strings/match.h"

#include "nlohmann/json.hpp"

namespace android::crashreport {
namespace {

nlohmann::json BuildSampleModulesJson() {
    nlohmann::json mod;
    mod["name"] = "/Users/测试_🚀_é/Library/Android/sdk/emulator/qemu-system-aarch64";
    mod["address"] = 0x400000ULL;
    mod["simple_annotations"] = nlohmann::json::array({
        nlohmann::json::array({"name", "build_variant", "value", "userdebug"}),
        nlohmann::json::array({"name", "upload_consent", "value", "never"}),
        nlohmann::json::array({"name", "kInit", "value", "-avd MyPhone -snapshot work_state"}),
    });
    mod["vectored_annotations"] = nlohmann::json::array({
        "dyld config: DYLD_LIBRARY_PATH=/Users/jpcottin/out/lib64:/Volumes/work/lib",
    });
    mod["annotation_objects"] = nlohmann::json::array({
        {{"name", "kQemu"},
         {"value",
          "avd_start.cc:234 bad dir: /Users/Jane Doe/.android/avd/My Secret.avd\n"
          "snapshot.cc:88 Failed to load snapshot 'banking_state'"}},
        {{"name", "7"}, {"value", "Opening C:\\Users\\Alice\\Sdk\\userdata.img"}},
        {{"name", "session_id"}, {"value", "11111111-2222-3333-4444-555555555555"}},
        // Not a log annotation, but filtered on upload all the same.
        {{"name", "session_phase"}, {"value", "Loading /Users/runtime_key/.android/avd/Phase.avd"}},
    });
    return nlohmann::json::array({mod});
}

TEST(FormatterTest, DimsUploadFilteredSpansInColorModeWhileKeepingLocalValuesVisible) {
    const std::string output =
            Formatter::FormatModuleAnnotationsForDisplay(BuildSampleModulesJson(),
                                                         /*use_color=*/true);

    EXPECT_TRUE(absl::StrContains(
            output, "Note: dim gray spans are kept locally for debugging and filtered out"));
    EXPECT_TRUE(absl::StrContains(
            output,
            "\033[90m/Users/测试_🚀_é/Library/Android/sdk/emulator/\033[0mqemu-system-aarch64"));
    EXPECT_TRUE(absl::StrContains(
            output, "-avd \033[90mMyPhone\033[0m -snapshot \033[90mwork_state\033[0m"));
    EXPECT_TRUE(absl::StrContains(
            output,
            "dyld config: "
            "DYLD_LIBRARY_PATH=\033[90m/Users/jpcottin/out/lib64:/Volumes/work/lib\033[0m"));
    EXPECT_TRUE(absl::StrContains(
            output, "bad dir: \033[90m/Users/Jane Doe/.android/avd/My Secret.avd\033[0m"));
    EXPECT_TRUE(
            absl::StrContains(output, "Failed to load snapshot '\033[90mbanking_state\033[0m'"));
    EXPECT_TRUE(absl::StrContains(output,
                                  "Opening \033[90mC:\\Users\\Alice\\Sdk\\userdata.img\033[0m"));
    EXPECT_TRUE(absl::StrContains(output, "upload_consent: never \033[90m[never uploaded]\033[0m"));
    EXPECT_TRUE(absl::StrContains(
            output,
            "session_phase: Loading \033[90m/Users/runtime_key/.android/avd/Phase.avd\033[0m"));
    // Non-sensitive metadata stays unflagged.
    EXPECT_TRUE(absl::StrContains(output, "build_variant: userdebug\n"));
    EXPECT_TRUE(absl::StrContains(output, "session_id: 11111111-2222-3333-4444-555555555555\n"));
}

TEST(FormatterTest, LabelsUploadFilteredSpansClearlyWhenColorDisabled) {
    const std::string output =
            Formatter::FormatModuleAnnotationsForDisplay(BuildSampleModulesJson(),
                                                         /*use_color=*/false);

    EXPECT_FALSE(absl::StrContains(output, "\033["));
    EXPECT_TRUE(absl::StrContains(output, "spans marked [filtered on upload: ...]"));
    EXPECT_TRUE(absl::StrContains(
            output,
            "[filtered on upload: "
            "/Users/测试_🚀_é/Library/Android/sdk/emulator/]qemu-system-aarch64"));
    EXPECT_TRUE(absl::StrContains(
            output,
            "-avd [filtered on upload: MyPhone] -snapshot [filtered on upload: work_state]"));
    EXPECT_TRUE(absl::StrContains(
            output, "bad dir: [filtered on upload: /Users/Jane Doe/.android/avd/My Secret.avd]"));
    EXPECT_TRUE(absl::StrContains(output, "upload_consent: never [never uploaded]"));
}

TEST(FormatterTest, OmitsFilterBannerWhenNoPiiIsPresent) {
    nlohmann::json mod;
    mod["name"] = "qemu-system-x86_64";
    mod["annotation_objects"] = nlohmann::json::array({
        {{"name", "kGrpc"}, {"value", "Server ready on port 8554"}},
        {{"name", "session_id"}, {"value", "11111111-2222-3333-4444-555555555555"}},
    });
    const std::string output = Formatter::FormatModuleAnnotationsForDisplay(
            nlohmann::json::array({mod}), /*use_color=*/false);

    EXPECT_FALSE(absl::StrContains(output, "filtered on upload"));
    EXPECT_TRUE(absl::StrContains(output, "Module: qemu-system-x86_64"));
    EXPECT_TRUE(absl::StrContains(output, "kGrpc: Server ready on port 8554"));
}

TEST(FormatterTest, HandlesNullOrEmptyModulesGracefully) {
    EXPECT_EQ(Formatter::FormatModuleAnnotationsForDisplay(nullptr, /*use_color=*/false), "");
    EXPECT_EQ(Formatter::FormatModuleAnnotationsForDisplay(nlohmann::json::array(),
                                                           /*use_color=*/true),
              "");
}

}  // namespace
}  // namespace android::crashreport
