// Copyright 2016 The Android Open Source Project
//
// This software is licensed under the terms of the GNU General Public
// License version 2, as published by the Free Software Foundation, and
// may be copied, distributed, and modified under those terms.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.

#include "android/cmdline_option.h"

#include <gtest/gtest.h>
#include <stdlib.h>

#include <string>
#include <vector>

#include "android/help.h"
#include "android/utils/stralloc.h"

TEST(CmdLineOptions, parsePort) {
    struct {
        const char* input;
        bool expectSuccess;
        int expectConsolePort;
        int expectAdbPort;
    } kData[] = {
        {"5554", true, 5554, 5555}, {"5555", true, 5555, 5556},  // Odd port.
        {"5552", true, 5552, 5553},                              // Port below lower bound of 5554.
        {"5553", true, 5553, 5554},                              // Port below lower bound of 5554.
        {"6000", true, 6000, 6001},                              // Port above upper bound.
        {"6001", true, 6001, 6002},                              // Even port above range
        {"foo", false, 0, 0},       {"5554trailingText", false, 0, 0},
        {"", false, 0, 0},          {nullptr, false, 0, 0},
    };

    for (const auto& data : kData) {
        int consolePort = 0;
        int adbPort = 0;
        bool result = android_parse_port_option(data.input, &consolePort, &adbPort);
        EXPECT_EQ(data.expectSuccess, result) << "Failed on test case: (" << data.input << ")";
        EXPECT_EQ(data.expectConsolePort, consolePort)
                << "Failed on test case: (" << data.input << ")";
        EXPECT_EQ(data.expectAdbPort, adbPort) << "Failed on test case: (" << data.input << ")";
    }
}

TEST(CmdLineOptions, parsePorts) {
    struct {
        const char* input;
        bool expectSuccess;
        int expectConsolePort;
        int expectAdbPort;
    } kData[] = {
        {"5554,5555", true, 5554, 5555},
        {"1,200", true, 1, 200},  // No restrictions on ports
        {"65000,7", true, 65000, 7},
        {"-2,5555", false, 0, 0},           // No negative values
        {"5554,-42", false, 0, 0},          // No negative values
        {" 5554, 5555", true, 5554, 5555},  // Leading spaces are fine
        {"5554 ,5555", false, 0, 0},        // But not trailing spaces
        {"5554,5555 ", false, 0, 0},        // But not trailing spaces
        {"5554,5555trailingText", false, 0, 0},
        {"5554trailingtext,5555", false, 0, 0},
        {"345,", false, 0, 0},
        {",678", false, 0, 0},
        {"123", false, 0, 0},
        {"123 456", false, 0, 0},
        {"0,234", false, 0, 0},  // No ports below 1
        {"234,0", false, 0, 0},
        {"65536,234", false, 0, 0},  // No ports above 65535
        {"234,65536", false, 0, 0},
        {nullptr, false, 0, 0},
    };

    for (const auto& data : kData) {
        int consolePort = 0, adbPort = 0;
        bool result = android_parse_ports_option(data.input, &consolePort, &adbPort);
        EXPECT_EQ(data.expectSuccess, result) << "Failed on test case: (" << data.input << ")";
        EXPECT_EQ(data.expectConsolePort, consolePort)
                << "Failed on test case: (" << data.input << ")";
        EXPECT_EQ(data.expectAdbPort, adbPort) << "Failed on test case: (" << data.input << ")";
    }
}

TEST(CmdLineOptions, validatePorts) {
    struct {
        int consolePortInput;
        int adbPortInput;
        bool expectSuccess;
    } kData[] = {
        {5554, 5555, true},  {5553, 5554, false},
        {5552, 5553, false}, {5584, 5585, true},  // At least 16 port combinations are supported.
        {5555, 5556, false},                      // Odd ports not allowed.
        {5552, 5553, false},                      // Port below lower bound.
        {5553, 5554, false},                      // Port below lower bound.
        {6000, 6001, false},                      // Port above upper bound.
        {6001, 6002, false},                      // Port above upper bound.
    };

    for (const auto& data : kData) {
        bool result = android_validate_ports(data.consolePortInput, data.adbPortInput);
        EXPECT_EQ(data.expectSuccess, result) << "Failed on test case: (" << data.consolePortInput
                                              << "," << data.adbPortInput << ")";
    }
}

TEST(CmdLineOptions, parseModemSimulatorPort) {
    struct {
        const char* input;
        bool expectSuccess;
        int expectModemSimulatorPort;
    } kData[] = {
        {"10000", true, 10000}, {"0", false, 0},  // No ports below 1
        {"65536", false, 0},                      // No ports above 65535
        {"foo", false, 0},      {"5554trailingText", false, 0},
        {"", false, 0},         {nullptr, false, 0},
    };

    for (const auto& data : kData) {
        int modemSimulatorPort = 0;
        bool result = modem_simulator_parse_port_option(data.input, &modemSimulatorPort);
        EXPECT_EQ(data.expectSuccess, result) << "Failed on test case: (" << data.input << ")";
        EXPECT_EQ(data.expectModemSimulatorPort, modemSimulatorPort)
                << "Failed on test case: (" << data.input << ")";
    }
}

TEST(CmdLineOptions, validateUserModeNetworkingOption) {
    struct {
        const char* input;
        bool expectSuccess;
    } kData[] = {
        {"ipv6=off,host=10.4.4.7,dhcpstart=10.4.4.4", true},
        {"ipv6=off,host=10.4.4.7,dns=10.0.2.3", false},
        {"", true},
        {"ipv6=", false},
        {",,", false},
    };
    for (const auto& data : kData) {
        bool result = android_validate_user_mode_networking_option(data.input);
        EXPECT_EQ(data.expectSuccess, result) << "Failed on test case: (" << data.input << ")";
    }
}

namespace {

// Runs android_parse_options() on |args| (without the program name). Returns
// its result and fills |opts| and |remaining|, the number of arguments left.
int parseOptions(std::vector<const char*> args, AndroidOptions* opts, int* remaining) {
    args.insert(args.begin(), "emulator");
    args.push_back(nullptr);
    int argc = static_cast<int>(args.size()) - 1;
    char** argv = const_cast<char**>(args.data());
    int result = android_parse_options(&argc, &argv, opts);
    *remaining = argc - 1;
    return result;
}

}  // namespace

TEST(CmdLineOptions, obsoleteOptionsAreIgnored) {
    AndroidOptions opts;
    int remaining = -1;

    // Obsolete options with a parameter must consume it, otherwise the
    // parser stops there and silently drops the remaining arguments.
    EXPECT_EQ(0, parseOptions({"-engine", "auto", "-ranchu", "-avd", "foo"}, &opts, &remaining));
    ASSERT_NE(nullptr, opts.avd);
    EXPECT_STREQ("foo", opts.avd);
    EXPECT_EQ(0, remaining);
    free(opts.avd);

    EXPECT_EQ(0, parseOptions({"-radio", "stdio", "-gps", "stdio", "-code-profile", "p",
                               "-cpu-delay", "1", "-avd", "foo"},
                              &opts, &remaining));
    ASSERT_NE(nullptr, opts.avd);
    EXPECT_STREQ("foo", opts.avd);
    EXPECT_EQ(0, remaining);
    free(opts.avd);

    EXPECT_EQ(0, parseOptions({"-nojni", "-no-jni", "-nand-limits", "x", "-snapstorage", "file",
                               "-no-accel", "-enable-vnc", "-avd", "foo"},
                              &opts, &remaining));
    ASSERT_NE(nullptr, opts.avd);
    EXPECT_STREQ("foo", opts.avd);
    EXPECT_EQ(0, remaining);
    free(opts.avd);

    // A trailing obsolete option without its parameter is not an error.
    EXPECT_EQ(0, parseOptions({"-avd", "foo", "-engine"}, &opts, &remaining));
    ASSERT_NE(nullptr, opts.avd);
    EXPECT_STREQ("foo", opts.avd);
    EXPECT_EQ(0, remaining);
    free(opts.avd);

    // Clear the stored "obsolete, ignored" warnings.
    android_log_parse_warnings();
}

TEST(CmdLineOptions, noSnapstorageIsStillParsed) {
    AndroidOptions opts;
    int remaining = -1;

    EXPECT_EQ(0, parseOptions({"-no-snapstorage"}, &opts, &remaining));
    EXPECT_EQ(1, opts.no_snapstorage);
    EXPECT_EQ(0, remaining);
}

TEST(CmdLineOptions, noNetsimModemIsParsed) {
    AndroidOptions opts;
    int remaining = -1;

    EXPECT_EQ(0, parseOptions({"-no-netsim-modem"}, &opts, &remaining));
    EXPECT_EQ(1, opts.no_netsim_modem);
    EXPECT_EQ(0, remaining);
}

TEST(CmdLineOptions, boolFlagWithEqualsValueDoesNotDropSubsequentOptions) {
    AndroidOptions opts;
    int remaining = -1;

    EXPECT_EQ(0, parseOptions({"-grpc", "10287", "-grpc-use-token=false", "-no-window", "-qemu",
                               "-L /share/qemu -smp cores=2", "-append",
                               "panic=3 clearcpuid=111 nopti enable_test_harness=1"},
                              &opts, &remaining));
    EXPECT_EQ(0, remaining);
    ASSERT_NE(nullptr, opts.grpc);
    EXPECT_STREQ("10287", opts.grpc);
    EXPECT_EQ(0, opts.grpc_use_token);
    EXPECT_EQ(1, opts.no_window);
    ASSERT_NE(nullptr, opts.qemu);
    EXPECT_STREQ("-L /share/qemu -smp cores=2", opts.qemu);
    ASSERT_NE(nullptr, opts.append);
    EXPECT_STREQ("panic=3 clearcpuid=111 nopti enable_test_harness=1", opts.append->param);
    free(opts.grpc);
    free(opts.qemu);
    free(opts.append->param);
    delete opts.append;

    EXPECT_EQ(0, parseOptions({"-grpc-use-token=true", "-no-window=0", "-no-audio=1"}, &opts,
                              &remaining));
    EXPECT_EQ(0, remaining);
    EXPECT_EQ(1, opts.grpc_use_token);
    EXPECT_EQ(0, opts.no_window);
    EXPECT_EQ(1, opts.no_audio);

    EXPECT_EQ(0,
              parseOptions({"-grpc-use-token=true", "-grpc-use-token=false"}, &opts, &remaining));
    EXPECT_EQ(0, remaining);
    EXPECT_EQ(0, opts.grpc_use_token);

    EXPECT_EQ(0, parseOptions({"-enable-vnc=false", "-no-window"}, &opts, &remaining));
    EXPECT_EQ(0, remaining);
    EXPECT_EQ(1, opts.no_window);
    android_log_parse_warnings();

    // An invalid value is not parsed: the argument stays in argv.
    EXPECT_EQ(0, parseOptions({"-grpc-use-token=invalid", "-no-window"}, &opts, &remaining));
    EXPECT_EQ(2, remaining);
    EXPECT_EQ(0, opts.no_window);

    EXPECT_EQ(0, parseOptions({"-debug-metrics=invalid", "-no-window"}, &opts, &remaining));
    EXPECT_EQ(2, remaining);
    EXPECT_EQ(0, opts.no_window);
}

TEST(CmdLineOptions, unrecognizedArgumentStopsParsingAndStaysInArgv) {
    AndroidOptions opts;
    int remaining = -1;

    EXPECT_EQ(0, parseOptions({"-unknown-option", "-no-window"}, &opts, &remaining));
    EXPECT_EQ(2, remaining);
    EXPECT_EQ(0, opts.no_window);

    EXPECT_EQ(0, parseOptions({"-bad_underscore", "-no-window"}, &opts, &remaining));
    EXPECT_EQ(2, remaining);
    EXPECT_EQ(0, opts.no_window);

    EXPECT_EQ(0, parseOptions({"positional", "-no-window"}, &opts, &remaining));
    EXPECT_EQ(2, remaining);
    EXPECT_EQ(0, opts.no_window);

    // Options that only the legacy emulator knows.
    EXPECT_EQ(0, parseOptions({"-no-window", "-crash-report-mode", "disabled"}, &opts, &remaining));
    EXPECT_EQ(2, remaining);
    EXPECT_EQ(1, opts.no_window);

    // The legacy emulator takes every argument after -qemu; this parser takes
    // one and leaves the rest in argv.
    std::vector<const char*> args = {"emulator", "-qemu", "-cpu", "host", nullptr};
    int argc = static_cast<int>(args.size()) - 1;
    char** argv = const_cast<char**>(args.data());
    EXPECT_EQ(0, android_parse_options(&argc, &argv, &opts));
    ASSERT_EQ(2, argc);
    EXPECT_STREQ("host", argv[1]);
    ASSERT_NE(nullptr, opts.qemu);
    EXPECT_STREQ("-cpu", opts.qemu);
    free(opts.qemu);
}

TEST(CmdLineOptions, describeUnparsedOption) {
    EXPECT_EQ("unknown option: -crash-report-mode (please use -help for a list of valid options)",
              android_describe_unparsed_option("-crash-report-mode"));
    EXPECT_EQ("unknown option: host (please use -help for a list of valid options)",
              android_describe_unparsed_option("host"));
    EXPECT_EQ("unknown option: -unknown=1 (please use -help for a list of valid options)",
              android_describe_unparsed_option("-unknown=1"));
    EXPECT_EQ("unknown option: -no_window=yes (please use -help for a list of valid options)",
              android_describe_unparsed_option("-no_window=yes"));
    EXPECT_EQ("invalid value 'yes' for option -no-window (expected true, false, 1 or 0)",
              android_describe_unparsed_option("-no-window=yes"));
    EXPECT_EQ("option -grpc does not accept '=<value>', use '-grpc <value>' instead",
              android_describe_unparsed_option("-grpc=8554"));
}

TEST(CmdLineOptions, portsSearchRangeOptionIsParsed) {
    AndroidOptions opts;
    int remaining = -1;

    EXPECT_EQ(0, parseOptions({}, &opts, &remaining));
    EXPECT_EQ(nullptr, opts.ports_search_range);
    EXPECT_EQ(0, remaining);

    EXPECT_EQ(0, parseOptions({"-ports-search-range", "5558,5590"}, &opts, &remaining));
    EXPECT_EQ(0, remaining);
    ASSERT_NE(nullptr, opts.ports_search_range);
    EXPECT_STREQ("5558,5590", opts.ports_search_range);
    free(opts.ports_search_range);

    EXPECT_EQ(0, parseOptions({"-ports-search-range=5558,5590"}, &opts, &remaining));
    EXPECT_EQ(1, remaining);
    EXPECT_EQ(nullptr, opts.ports_search_range);
    EXPECT_EQ(
            "option -ports-search-range does not accept '=<value>', use '-ports-search-range "
            "<value>' instead",
            android_describe_unparsed_option("-ports-search-range=5558,5590"));

    STRALLOC_DEFINE(help);
    EXPECT_EQ(0, android_help_for_option("ports-search-range", help));
    EXPECT_NE(std::string(stralloc_cstr(help)).find("5554,5585"), std::string::npos);
    stralloc_reset(help);
}

TEST(CmdLineOptions, freeOptionsReleasesAtAvdRepeatedParamsAndLists) {
    AndroidOptions opts{};
    int remaining = -1;

    EXPECT_EQ(0, parseOptions({"-avd", "first", "@second", "-snapshot", "-feature", "Vulkan",
                               "-feature", "GuestAngle"},
                              &opts, &remaining));
    EXPECT_EQ(0, remaining);
    ASSERT_NE(nullptr, opts.avd);
    EXPECT_STREQ("second", opts.avd);
    ASSERT_NE(nullptr, opts.snapshot);
    EXPECT_STREQ("default_boot", opts.snapshot);
    ASSERT_NE(nullptr, opts.feature);

    android_free_options(&opts);
    EXPECT_EQ(nullptr, opts.avd);
    EXPECT_EQ(nullptr, opts.snapshot);
    EXPECT_EQ(nullptr, opts.feature);
    // Idempotent second call.
    android_free_options(&opts);

    // Partial allocations before a missing-parameter parse failure are also released.
    EXPECT_EQ(-1, parseOptions({"@first", "-feature", "Vulkan", "-debug"}, &opts, &remaining));
    EXPECT_EQ(nullptr, opts.avd);
    EXPECT_EQ(nullptr, opts.feature);
    EXPECT_EQ("-debug must be followed by tags (see -help-verbose)", android_last_parse_error());

    EXPECT_EQ(-1, parseOptions({"@first", "-feature", "Vulkan", "-avd"}, &opts, &remaining));
    EXPECT_EQ(nullptr, opts.avd);
    EXPECT_EQ(nullptr, opts.feature);
    EXPECT_EQ("-avd must be followed by parameter (see -help-avd)", android_last_parse_error());

    EXPECT_EQ(0, parseOptions({"-no-window"}, &opts, &remaining));
    EXPECT_TRUE(android_last_parse_error().empty());
}

TEST(CmdLineOptions, androidSerialNoOptionIsParsedAndHelpMatchesCddPattern) {
    AndroidOptions opts{};
    int remaining = -1;

    EXPECT_EQ(0, parseOptions({"-android-serialno", "omnilabarm0"}, &opts, &remaining));
    EXPECT_EQ(0, remaining);
    ASSERT_NE(nullptr, opts.android_serialno);
    EXPECT_STREQ("omnilabarm0", opts.android_serialno);
    android_free_options(&opts);
    EXPECT_EQ(nullptr, opts.android_serialno);

    STRALLOC_DEFINE(help);
    EXPECT_EQ(0, android_help_for_option("android-serialno", help));
    const std::string help_text(stralloc_cstr(help));
    EXPECT_NE(help_text.find("\"^[a-zA-Z0-9._,-]+$\""), std::string::npos);
    EXPECT_EQ(help_text.find("^[a-zA-Z0-9._-,]+$"), std::string::npos);
    stralloc_reset(help);

    STRALLOC_DEFINE(list_help);
    android_help_list_options(list_help);
    const std::string list_text(stralloc_cstr(list_help));
    const size_t flag_pos = list_text.find("-android-serialno");
    ASSERT_NE(flag_pos, std::string::npos);
    const size_t next_line = list_text.find('\n', flag_pos);
    const std::string flag_line = list_text.substr(flag_pos, next_line - flag_pos);
    EXPECT_NE(flag_line.find("\"^[a-zA-Z0-9._,-]+$\""), std::string::npos);
    EXPECT_EQ(flag_line.find("^[a-zA-Z0-9._-,]+$"), std::string::npos);
    stralloc_reset(list_help);
}
