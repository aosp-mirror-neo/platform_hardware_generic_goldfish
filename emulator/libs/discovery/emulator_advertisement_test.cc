// Copyright (C) 2026 The Android Open Source Project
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

#include "goldfish/discovery/emulator_advertisement.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/ascii.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/strip.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"

#include "android/base/bazel_info.h"
#include "android/base/system.h"
#include "android/base/testing/test_temp_dir.h"
#include "android/process/command.h"
#include "android/process/process.h"
#include "goldfish/file/file.h"

namespace goldfish::discovery {

namespace fs = std::filesystem;
using ::testing::Not;

namespace {

class ScopedNamedProcess {
  private:
    struct Passkey {
        explicit Passkey() = default;
    };

  public:
    explicit ScopedNamedProcess(Passkey, std::unique_ptr<android::base::ObservableProcess> proc,
                                std::string name)
            : proc_(std::move(proc)), name_(std::move(name)) {}

    static std::unique_ptr<ScopedNamedProcess> Start(const fs::path& bin_dir,
                                                     std::string_view name) {
#ifdef _WIN32
        constexpr std::string_view kExeSuffix = ".exe";
#else
        constexpr std::string_view kExeSuffix = "";
#endif
        const fs::path src = android::base::Bazel::RunfilesPath(
                absl::StrCat("goldfish+/emulator/libs/process/sleep_emu", kExeSuffix));
        std::error_code ec;
        fs::create_directories(bin_dir, ec);
        EXPECT_FALSE(ec) << "Failed to create " << bin_dir << ": " << ec.message();
        const fs::path dst = bin_dir / absl::StrCat(name, kExeSuffix);
        fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
        EXPECT_FALSE(ec) << "Failed to copy " << src << " to " << dst << ": " << ec.message();
        if (ec) {
            return nullptr;
        }
#ifndef _WIN32
        android::base::file::chmod(dst, 0700).IgnoreError();
#endif
        auto proc = android::base::Command::Create({dst.string(), "--sleep", "60s"}).Execute();
        EXPECT_NE(proc, nullptr) << "Failed to launch " << dst;
        if (!proc) {
            return nullptr;
        }
        return std::make_unique<ScopedNamedProcess>(Passkey{}, std::move(proc), std::string(name));
    }

    ~ScopedNamedProcess() {
        if (proc_) {
            proc_->Terminate();
        }
    }

    ScopedNamedProcess(const ScopedNamedProcess&) = delete;
    ScopedNamedProcess& operator=(const ScopedNamedProcess&) = delete;
    ScopedNamedProcess(ScopedNamedProcess&&) = delete;
    ScopedNamedProcess& operator=(ScopedNamedProcess&&) = delete;

    void WaitUntilExecVisible() const {
        // Between fork()/clone() and execve(), /proc/<pid>/cmdline can still contain
        // the parent test binary's name. Poll until the OS reports the exec'd binary.
        const std::string expected_lower = absl::AsciiStrToLower(name_);
        const absl::Time deadline = absl::Now() + absl::Seconds(10);
        auto observed = android::base::Process::FromPid(proc_->pid());
        ASSERT_NE(observed, nullptr);
        std::string exe;
        while (absl::Now() < deadline) {
            exe = observed->Exe();
            std::string_view basename = exe;
            if (const size_t slash = basename.find_last_of("/\\");
                slash != std::string_view::npos) {
                basename.remove_prefix(slash + 1);
            }
            const std::string lower = absl::AsciiStrToLower(basename);
            std::string_view stem = absl::StripSuffix(lower, " (deleted)");
            stem = absl::StripSuffix(stem, ".exe");
            if (stem == expected_lower) {
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        ADD_FAILURE() << "Timed out waiting for pid " << proc_->pid()
                      << " Exe() basename to equal '" << name_ << "'; last observed: '" << exe
                      << "'";
    }

    android::base::Pid Pid() const { return proc_->pid(); }

  private:
    std::unique_ptr<android::base::ObservableProcess> proc_;
    std::string name_;
};

}  // namespace

class EmulatorAdvertisementTest : public ::testing::Test {
  protected:
    void SetUp() override {
        test_dir_ = scoped_dir_.Path() / "running";
        fs::create_directories(test_dir_);
    }

    android::base::TestTempDir scoped_dir_{"discovery_test"};
    fs::path test_dir_;
};

TEST_F(EmulatorAdvertisementTest, WriteAndRemove) {
    EmulatorProperties props = {{"key1", "val1"}, {"key2", "val2"}};

    // Mock liveness checker that considers everything alive.
    auto checker = [](fs::path my_file, fs::path discovery_file) { return true; };

    {
        auto ad = EmulatorAdvertisement::Create(test_dir_, checker);
        ASSERT_THAT(ad, absl_testing::IsOk());

        EXPECT_THAT((*ad)->Write(props), absl_testing::IsOk());

        // Verify file exists and contains properties.
        bool found = false;
        for (const auto& entry : fs::directory_iterator(test_dir_)) {
            if (entry.path().extension() == ".ini") {
                found = true;
                std::ifstream ifs(entry.path());
                std::string line;
                bool has_key1 = false;
                bool has_key2 = false;
                while (std::getline(ifs, line)) {
                    if (line == "key1=val1") has_key1 = true;
                    if (line == "key2=val2") has_key2 = true;
                }
                EXPECT_TRUE(has_key1);
                EXPECT_TRUE(has_key2);
            }
        }
        EXPECT_TRUE(found);
    }

    // Verify file is removed.
    EXPECT_TRUE(fs::is_empty(test_dir_));
}

TEST_F(EmulatorAdvertisementTest, DiscoverRunningEmulators) {
    EmulatorProperties props = {{"key1", "val1"}};

    // Mock liveness checker that considers everything alive.
    auto checker = [](fs::path my_file, fs::path discovery_file) { return true; };

    auto ad = EmulatorAdvertisement::Create(test_dir_, checker);
    ASSERT_THAT(ad, absl_testing::IsOk());
    EXPECT_THAT((*ad)->Write(props), absl_testing::IsOk());

    // Create another fake active file.
    fs::path other_file = test_dir_ / "pid_888.ini";
    {
        std::ofstream ofs(other_file);
        ofs << "key=val\n";
    }

    auto discovered = DiscoverRunningEmulators(test_dir_, checker);
    EXPECT_THAT(discovered, absl_testing::IsOk());

    // Should discover the other file, but not ours.
    EXPECT_EQ(discovered->size(), 1);
    EXPECT_EQ((*discovered)[0].filename(), "pid_888.ini");
}

TEST_F(EmulatorAdvertisementTest, DiscoverRunningEmulatorsIgnoresJwkDirectoriesAndTempFiles) {
    auto ad = EmulatorAdvertisement::Create(test_dir_);
    ASSERT_THAT(ad, absl_testing::IsOk());
    ASSERT_THAT((*ad)->Write({{"port.serial", "5556"}}), absl_testing::IsOk());
    ASSERT_THAT((*ad)->CreateJwkDirectory("tok"), absl_testing::IsOk());

    const fs::path peer_dir = test_dir_ / "888";
    ASSERT_TRUE(fs::create_directories(peer_dir / "jwks"));
    const fs::path peer_tmp = test_dir_ / "pid_888.ini.tmp";
    std::ofstream{peer_tmp} << "port.serial=5558\n";
    const fs::path peer_staging = test_dir_ / "pid_888.ini.tmp.tmp.AbCdEf";
    std::ofstream{peer_staging} << "port.serial=5558\n";
    const fs::path peer_file = test_dir_ / "pid_888.ini";
    std::ofstream{peer_file} << "port.serial=5554\n";

    // Default liveness accepts <pid>/ dirs and .ini.tmp for GC, so DiscoverRunningEmulators
    // must filter them out (including our own <pid>/ JWK directory).
    auto discovered_default = DiscoverRunningEmulators(test_dir_);
    ASSERT_THAT(discovered_default, absl_testing::IsOk());
    EXPECT_TRUE(discovered_default->empty());

    auto always_alive = [](fs::path /*my_file*/, fs::path /*discovery_file*/) { return true; };
    auto discovered = DiscoverRunningEmulators(test_dir_, always_alive);
    ASSERT_THAT(discovered, absl_testing::IsOk());
    EXPECT_THAT(*discovered, testing::UnorderedElementsAre(peer_file));

    auto matched_any = DiscoverEmulatorWithProperties({}, test_dir_, always_alive);
    ASSERT_THAT(matched_any, absl_testing::IsOkAndHolds(peer_file));
}

TEST_F(EmulatorAdvertisementTest, PreservesAndDiscoversLiveEmulatorsAndCleansUpStaleEntries) {
    const fs::path bin_dir = scoped_dir_.Path() / "bins";
    std::vector<std::unique_ptr<ScopedNamedProcess>> live_emulators;
    std::vector<fs::path> expected_emulator_files;
    for (const std::string_view name :
         {"qemu-system-x86_64-headless", "EMULATOR-HEADLESS", "emulator64-x86", "emulator"}) {
        auto proc = ScopedNamedProcess::Start(bin_dir, name);
        ASSERT_NE(proc, nullptr);
        live_emulators.push_back(std::move(proc));
    }

    std::vector<std::unique_ptr<ScopedNamedProcess>> non_emulators;
    std::vector<fs::path> non_emulator_files;
    for (const std::string_view name : {"qemu-img", "qemu-system-", "my-emulator"}) {
        auto proc = ScopedNamedProcess::Start(bin_dir, name);
        ASSERT_NE(proc, nullptr);
        non_emulators.push_back(std::move(proc));
    }

    for (const auto& proc : live_emulators) {
        ASSERT_NO_FATAL_FAILURE(proc->WaitUntilExecVisible());
        const fs::path ini = test_dir_ / absl::StrFormat("pid_%d.ini", proc->Pid());
        std::ofstream{ini} << "pid=" << proc->Pid() << "\n";
        expected_emulator_files.push_back(ini);
    }
    for (const auto& proc : non_emulators) {
        ASSERT_NO_FATAL_FAILURE(proc->WaitUntilExecVisible());
        const fs::path ini = test_dir_ / absl::StrFormat("pid_%d.ini", proc->Pid());
        std::ofstream{ini} << "pid=" << proc->Pid() << "\n";
        non_emulator_files.push_back(ini);
    }

    // Live QEMU2 peer's <pid>/ JWK dir, in-flight .ini.tmp, and POSIX
    // CreatePrivateFileExclusive() staging file (.ini.tmp.tmp.XXXXXX) must be
    // ignored by discovery yet preserved during garbage collection.
    const auto qemu2_pid = live_emulators[0]->Pid();
    const fs::path qemu2_jwk_dir = test_dir_ / std::to_string(qemu2_pid) / "jwks";
    ASSERT_TRUE(fs::create_directories(qemu2_jwk_dir));
    const fs::path qemu2_tmp_file = test_dir_ / absl::StrFormat("pid_%d.ini.tmp", qemu2_pid);
    std::ofstream{qemu2_tmp_file} << "port.serial=5554\n";
    const fs::path qemu2_staging_file =
            test_dir_ / absl::StrFormat("pid_%d.ini.tmp.tmp.AbCdEf", qemu2_pid);
    std::ofstream{qemu2_staging_file} << "port.serial=5554\n";

    // Dead PID discovery file, stale temp file, and stale staging file.
    android::base::Pid dead_pid = 900000;
    for (; dead_pid < 910000; ++dead_pid) {
        auto proc = android::base::Process::FromPid(dead_pid);
        if (!proc || !proc->IsAlive()) {
            break;
        }
    }
    ASSERT_LT(dead_pid, 910000);
    const fs::path dead_file = test_dir_ / absl::StrFormat("pid_%d.ini", dead_pid);
    std::ofstream{dead_file} << "k=v\n";
    const fs::path dead_tmp_file = test_dir_ / absl::StrFormat("pid_%d.ini.tmp", dead_pid);
    std::ofstream{dead_tmp_file} << "k=v\n";
    const fs::path dead_staging_file =
            test_dir_ / absl::StrFormat("pid_%d.ini.tmp.tmp.AbCdEf", dead_pid);
    std::ofstream{dead_staging_file} << "k=v\n";

    // Malformed filenames/dirs that sscanf("pid_%d.ini") used to accept must be ignored
    // by discovery and deleted by garbage collection.
    const auto me = android::base::Process::Me()->pid();
    std::vector<fs::path> bad_entries;
    for (const std::string& bad_name : {
             std::string("not_a_pid.ini"),
             std::string("pid_0.ini"),
             std::string("pid_-1.ini"),
             absl::StrFormat("pid_%d.foo", me),
             absl::StrFormat("pid_%d.ini.bak", me),
             absl::StrFormat("pid_%d.ini.tmp.tmp.", me),
             absl::StrFormat("pid_+%d.ini", me),
             absl::StrFormat("pid_ %d.ini", me),
         }) {
        const fs::path p = test_dir_ / bad_name;
        std::ofstream{p} << "k=v\n";
        bad_entries.push_back(p);
    }
    for (const std::string& bad_dir : {
             std::string("0"),
             std::string("-1"),
             absl::StrFormat("%dabc", me),
             absl::StrFormat("+%d", me),
         }) {
        const fs::path d = test_dir_ / bad_dir;
        ASSERT_TRUE(fs::create_directories(d));
        bad_entries.push_back(d);
    }

    // Default read-only discovery finds only the live emulator .ini files.
    auto discovered = DiscoverRunningEmulators(test_dir_);
    ASSERT_THAT(discovered, absl_testing::IsOk());
    EXPECT_THAT(*discovered, testing::UnorderedElementsAreArray(expected_emulator_files));

    auto matched = DiscoverEmulatorWithProperties({{"pid", std::to_string(qemu2_pid)}}, test_dir_);
    ASSERT_THAT(matched, absl_testing::IsOkAndHolds(expected_emulator_files[0]));

    // Creating and destroying an EmulatorAdvertisement with default liveness must remove
    // our own artifacts and garbage-collect dead, non-emulator, and malformed entries while
    // preserving all live emulators (including QEMU2 headless, its JWK dir, and its .ini.tmp).
    const fs::path own_file = test_dir_ / absl::StrFormat("pid_%d.ini", me);
    const fs::path own_dir = test_dir_ / std::to_string(me);
    {
        auto ad = EmulatorAdvertisement::Create(test_dir_);
        ASSERT_THAT(ad, absl_testing::IsOk());
        ASSERT_THAT((*ad)->Write({{"port.serial", "5556"}}), absl_testing::IsOk());
        ASSERT_THAT((*ad)->CreateJwkDirectory("tok"), absl_testing::IsOk());
    }

    EXPECT_FALSE(fs::exists(own_file));
    EXPECT_FALSE(fs::exists(own_dir));
    for (const fs::path& emu_file : expected_emulator_files) {
        EXPECT_TRUE(fs::exists(emu_file)) << emu_file;
    }
    EXPECT_TRUE(fs::exists(qemu2_jwk_dir));
    EXPECT_TRUE(fs::exists(qemu2_tmp_file));
    EXPECT_TRUE(fs::exists(qemu2_staging_file));

    for (const fs::path& non_emu_file : non_emulator_files) {
        EXPECT_FALSE(fs::exists(non_emu_file)) << non_emu_file;
    }
    EXPECT_FALSE(fs::exists(dead_file));
    EXPECT_FALSE(fs::exists(dead_tmp_file));
    EXPECT_FALSE(fs::exists(dead_staging_file));
    for (const fs::path& bad_entry : bad_entries) {
        EXPECT_FALSE(fs::exists(bad_entry)) << bad_entry;
    }

#ifndef _WIN32
    // Non-file/non-dir entry (dangling symlink) must be ignored by discovery.
    const fs::path symlink_dir = test_dir_ / "symlink_check";
    ASSERT_TRUE(fs::create_directories(symlink_dir));
    const fs::path dangling = symlink_dir / absl::StrFormat("pid_%d.ini", qemu2_pid);
    fs::create_symlink(symlink_dir / "nonexistent_target", dangling);
    auto symlink_discovered = DiscoverRunningEmulators(symlink_dir);
    ASSERT_THAT(symlink_discovered, absl_testing::IsOk());
    EXPECT_TRUE(symlink_discovered->empty());
#endif
}

TEST_F(EmulatorAdvertisementTest, ReadOnlyDiscoveryDoesNotRemoveOrGarbageCollect) {
    auto always_alive = [](fs::path /*my_file*/, fs::path /*discovery_file*/) { return true; };
    auto always_dead = [](fs::path /*my_file*/, fs::path /*discovery_file*/) { return false; };

    auto owner = EmulatorAdvertisement::Create(test_dir_, always_alive);
    ASSERT_THAT(owner, absl_testing::IsOk());
    ASSERT_THAT((*owner)->Write({{"port.serial", "5556"}}), absl_testing::IsOk());
    auto jwk_dir = (*owner)->CreateJwkDirectory("tok");
    ASSERT_THAT(jwk_dir, absl_testing::IsOk());

    const fs::path own_file =
            test_dir_ / absl::StrFormat("pid_%d.ini", android::base::Process::Me()->pid());
    const fs::path other_file = test_dir_ / "pid_999.ini";
    const fs::path other_dir = test_dir_ / "999";
    {
        std::ofstream ofs(other_file);
        ofs << "port.serial=5554\n";
    }
    ASSERT_TRUE(fs::create_directories(other_dir / "jwks"));

    // Read-only discovery queries (like console or gRPC client lookups) must neither remove
    // this process's advertisement nor garbage-collect other entries.
    auto discovered = DiscoverRunningEmulators(test_dir_, always_dead);
    ASSERT_THAT(discovered, absl_testing::IsOk());
    EXPECT_TRUE(discovered->empty());

    auto matched =
            DiscoverEmulatorWithProperties({{"port.serial", "5554"}}, test_dir_, always_dead);
    EXPECT_THAT(matched, Not(absl_testing::IsOk()));

    EXPECT_TRUE(fs::exists(own_file));
    EXPECT_TRUE(fs::exists(*jwk_dir));
    EXPECT_TRUE(fs::exists(other_file));
    EXPECT_TRUE(fs::exists(other_dir));
}

TEST_F(EmulatorAdvertisementTest, DestructorGarbageCollectsAfterWrite) {
    auto only_self_alive = [](fs::path my_file, fs::path discovery_file) {
        return discovery_file == my_file;
    };

    const fs::path stale_file = test_dir_ / "pid_999.ini";
    const fs::path stale_dir = test_dir_ / "999";
    {
        std::ofstream ofs(stale_file);
        ofs << "key=val\n";
    }
    ASSERT_TRUE(fs::create_directories(stale_dir));

    {
        auto ad = EmulatorAdvertisement::Create(test_dir_, only_self_alive);
        ASSERT_THAT(ad, absl_testing::IsOk());
        ASSERT_THAT((*ad)->Write({{"key1", "val1"}}), absl_testing::IsOk());
    }

    EXPECT_FALSE(fs::exists(stale_file));
    EXPECT_FALSE(fs::exists(stale_dir));
    EXPECT_TRUE(fs::is_empty(test_dir_));
}

TEST_F(EmulatorAdvertisementTest, DestructorCleansUpAfterCreateJwkDirectoryOnly) {
    auto always_dead = [](fs::path /*my_file*/, fs::path /*discovery_file*/) { return false; };
    const fs::path stale_file = test_dir_ / "pid_999.ini";
    std::ofstream{stale_file} << "key=val\n";
    const fs::path pid_dir = test_dir_ / std::to_string(android::base::Process::Me()->pid());

    {
        auto ad = EmulatorAdvertisement::Create(test_dir_, always_dead);
        ASSERT_THAT(ad, absl_testing::IsOk());
        auto jwk_dir = (*ad)->CreateJwkDirectory("only-jwk");
        ASSERT_THAT(jwk_dir, absl_testing::IsOk());
        EXPECT_TRUE(fs::exists(*jwk_dir));
    }

    EXPECT_FALSE(fs::exists(pid_dir));
    EXPECT_FALSE(fs::exists(stale_file));
    EXPECT_TRUE(fs::is_empty(test_dir_));
}

TEST_F(EmulatorAdvertisementTest, WriteAndDiscoverInUnicodeDirectory) {
    if (!android::base::System::IsUtf8CodePage()) {
        GTEST_SKIP() << "Requires active UTF-8 code page for non-ASCII paths";
    }
    const fs::path unicode_dir = test_dir_ / fs::path(std::u8string_view(u8"测试_🚀_é"));
    ASSERT_TRUE(fs::create_directories(unicode_dir));
    auto always_alive = [](fs::path /*my_file*/, fs::path /*discovery_file*/) { return true; };

    const fs::path peer_file = unicode_dir / "pid_888.ini";
    {
        std::ofstream ofs(peer_file);
        ofs << "port.serial=5554\n";
    }

    const fs::path expected =
            unicode_dir / absl::StrFormat("pid_%d.ini", android::base::Process::Me()->pid());
    {
        auto ad = EmulatorAdvertisement::Create(unicode_dir, always_alive);
        ASSERT_THAT(ad, absl_testing::IsOk());
        ASSERT_THAT((*ad)->Write({{"port.serial", "5556"}}), absl_testing::IsOk());
        auto jwk_dir = (*ad)->CreateJwkDirectory("tok");
        ASSERT_THAT(jwk_dir, absl_testing::IsOk());
        EXPECT_TRUE(fs::exists(expected));
        EXPECT_TRUE(fs::exists(*jwk_dir));

        auto content = android::base::file::read_whole_file(expected, /*binary=*/false);
        ASSERT_THAT(content, absl_testing::IsOk());
        EXPECT_THAT(*content, testing::HasSubstr("port.serial=5556"));

        auto discovered = DiscoverRunningEmulators(unicode_dir, always_alive);
        ASSERT_THAT(discovered, absl_testing::IsOk());
        EXPECT_THAT(*discovered, testing::Contains(peer_file));

        auto matched = DiscoverEmulatorWithProperties({{"port.serial", "5554"}}, unicode_dir,
                                                      always_alive);
        ASSERT_THAT(matched, absl_testing::IsOkAndHolds(peer_file));
    }

    EXPECT_FALSE(fs::exists(expected));
    EXPECT_TRUE(fs::exists(peer_file));
}

TEST_F(EmulatorAdvertisementTest, DiscoverRunningEmulatorsMissingDirectory) {
    EXPECT_THAT(DiscoverRunningEmulators({}),
                absl_testing::StatusIs(absl::StatusCode::kInvalidArgument));
    fs::remove_all(test_dir_);
    EXPECT_THAT(DiscoverRunningEmulators(test_dir_),
                absl_testing::StatusIs(absl::StatusCode::kNotFound,
                                       testing::HasSubstr(test_dir_.string())));
}

TEST_F(EmulatorAdvertisementTest, CreateJwkDirectory) {
    auto ad = EmulatorAdvertisement::Create(test_dir_);
    ASSERT_THAT(ad, absl_testing::IsOk());
    std::string token = "test_token";
    auto res = (*ad)->CreateJwkDirectory(token);
    EXPECT_THAT(res, absl_testing::IsOk());

    fs::path expected_path =
            test_dir_ / std::to_string(android::base::Process::Me()->pid()) / "jwks" / token;
    EXPECT_EQ(*res, expected_path);
    EXPECT_TRUE(fs::is_directory(expected_path));

    // Verify permissions are 0700
    EXPECT_THAT(android::base::file::mode(expected_path),
                absl_testing::IsOkAndHolds(
                        ::testing::Truly([](unsigned mode) { return (mode & 0700) == 0700; })));
}

TEST_F(EmulatorAdvertisementTest, WritePermissionDenied) {
#ifdef _WIN32
    GTEST_SKIP() << "Skipping test on Windows due to different chmod behavior.";
#endif
    EmulatorProperties props = {{"key1", "val1"}};
    auto ad = EmulatorAdvertisement::Create(test_dir_);
    ASSERT_THAT(ad, absl_testing::IsOk());
    android::base::file::chmod(test_dir_, 0444).IgnoreError();
    auto status = (*ad)->Write(props);
    EXPECT_THAT(status, Not(absl_testing::IsOk()));
    android::base::file::chmod(test_dir_, 0777).IgnoreError();
}

TEST_F(EmulatorAdvertisementTest, CreateValidatesDirectory) {
    EXPECT_THAT(EmulatorAdvertisement::Create({}),
                absl_testing::StatusIs(absl::StatusCode::kInvalidArgument));

    const fs::path missing = test_dir_ / "missing";
    EXPECT_THAT(EmulatorAdvertisement::Create(missing),
                absl_testing::StatusIs(absl::StatusCode::kNotFound,
                                       testing::HasSubstr(missing.string())));

    const fs::path regular_file = test_dir_ / "not_a_dir";
    {
        std::ofstream out(regular_file);
        out << "x";
    }
    EXPECT_THAT(EmulatorAdvertisement::Create(regular_file),
                absl_testing::StatusIs(absl::StatusCode::kNotFound,
                                       testing::HasSubstr(regular_file.string())));

    const fs::path expected_file =
            test_dir_ / absl::StrFormat("pid_%d.ini", android::base::Process::Me()->pid());
    {
        auto ad = EmulatorAdvertisement::Create(test_dir_, [](fs::path, fs::path) { return true; });
        ASSERT_THAT(ad, absl_testing::IsOk());
        ASSERT_THAT((*ad)->Write({{"key1", "val1"}}), absl_testing::IsOk());
        EXPECT_TRUE(fs::exists(expected_file));
    }
    EXPECT_FALSE(fs::exists(expected_file));
}

}  // namespace goldfish::discovery
