#include "avd_info_device.h"

#include <gtest/gtest.h>

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/base/log_severity.h"
#include "absl/log/scoped_mock_log.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/str_cat.h"
#include "gmock/gmock.h"

#include "android/base/system.h"
#include "android/base/testing/test_system.h"
#include "android/cmdline_definitions.h"
#include "android/status/status_matcher_macros.h"
#include "emulator_config.h"
#include "fake_emulator.h"
#include "goldfish/metrics/configure_metrics_writer.h"
#include "snapshot_device.h"

namespace android::goldfish::test {

using ::testing::ElementsAre;
using ::testing::EndsWith;
using ::testing::Eq;
using ::testing::HasSubstr;
using ::testing::Not;
using ::testing::Return;
using ::testing::ReturnRef;
using ::testing::StartsWith;

TEST(AvdInfoDeviceTest, Basic) {
    FakeEmulator emu;

    AvdInfoDevice dev(/*factory_boot=*/false);
    EXPECT_THAT(dev.initialize(emu.config()), absl_testing::IsOk());
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                ::testing::ElementsAre(Eq("-device"), ::testing::HasSubstr("avdstart,")));
}

TEST(AvdInfoDeviceTest, DefaultEnablesSnapshotUpdateTime) {
    FakeEmulator emu;

    AvdInfoDevice dev(/*factory_boot=*/false);
    EXPECT_THAT(dev.initialize(emu.config()), absl_testing::IsOk());
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                ::testing::ElementsAre(
                        Eq("-device"),
                        ::testing::AllOf(::testing::HasSubstr("avdstart,"),
                                         ::testing::HasSubstr("snapshot_update_time=true"))));
}

TEST(AvdInfoDeviceTest, NoSnapshotUpdateTimeDisablesSnapshotUpdateTime) {
    AndroidOptions opts{};
    opts.no_snapshot_update_time = true;
    FakeEmulator emu(opts);

    AvdInfoDevice dev(/*factory_boot=*/false);
    EXPECT_THAT(dev.initialize(emu.config()), absl_testing::IsOk());
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                ::testing::ElementsAre(
                        Eq("-device"),
                        ::testing::AllOf(::testing::HasSubstr("avdstart,"),
                                         ::testing::HasSubstr("snapshot_update_time=false"))));
}

// Hardware video decoding is on unless -no-hw-video-decode is passed; the
// ANDROID_EMU_MEDIA_HW_DECODE environment variable overrides both, and
// ANDROID_EMU_VAAPI_DEVICE is forwarded when set.
TEST(AvdInfoDeviceTest, HwVideoDecodeDefaultsOn) {
    base::TestSystem sys("");
    FakeEmulator emu;
    AvdInfoDevice dev(/*factory_boot=*/false);
    EXPECT_THAT(dev.initialize(emu.config()), absl_testing::IsOk());
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                ::testing::ElementsAre(Eq("-device"),
                                       ::testing::AllOf(HasSubstr("hw_video_decode=true"),
                                                        Not(HasSubstr("vaapi_device=")))));
}

TEST(AvdInfoDeviceTest, NoHwVideoDecodeFlagTurnsItOff) {
    base::TestSystem sys("");
    AndroidOptions opts{};
    opts.no_hw_video_decode = true;
    FakeEmulator emu(opts);
    AvdInfoDevice dev(/*factory_boot=*/false);
    EXPECT_THAT(dev.initialize(emu.config()), absl_testing::IsOk());
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                ::testing::ElementsAre(Eq("-device"), HasSubstr("hw_video_decode=false")));
}

TEST(AvdInfoDeviceTest, HwVideoDecodeEnvOverridesFlag) {
    base::TestSystem sys("");
    sys.EnvSet(std::string(kHwVideoDecodeEnv), "1");
    sys.EnvSet(std::string(kVaapiDeviceEnv), "/dev/dri/renderD129");
    AndroidOptions opts{};
    opts.no_hw_video_decode = true;
    FakeEmulator emu(opts);
    AvdInfoDevice dev(/*factory_boot=*/false);
    EXPECT_THAT(dev.initialize(emu.config()), absl_testing::IsOk());
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                ::testing::ElementsAre(
                        Eq("-device"),
                        ::testing::AllOf(HasSubstr("hw_video_decode=true"),
                                         HasSubstr("vaapi_device=/dev/dri/renderD129"))));

    sys.EnvSet(std::string(kHwVideoDecodeEnv), "0");
    FakeEmulator emu_default;
    AvdInfoDevice dev_default(/*factory_boot=*/false);
    EXPECT_THAT(dev_default.initialize(emu_default.config()), absl_testing::IsOk());
    EXPECT_THAT(dev_default.getQemuParameters(emu_default.config()),
                ::testing::ElementsAre(Eq("-device"), HasSubstr("hw_video_decode=false")));
}

TEST(AvdInfoDeviceTest, HwVideoDecodeInvalidEnvLogsFallbackAndVaapiEscapes) {
    base::TestSystem sys("");
    sys.EnvSet(std::string(kHwVideoDecodeEnv), "yes");
    sys.EnvSet(std::string(kVaapiDeviceEnv), "/dev/dri/r\xc3\xa9nder,D129");
    AndroidOptions opts{};
    opts.no_hw_video_decode = true;
    FakeEmulator emu(opts);
    AvdInfoDevice dev(/*factory_boot=*/false);

    absl::ScopedMockLog log;
    EXPECT_CALL(log, Log(absl::LogSeverity::kWarning, ::testing::_,
                         ::testing::AllOf(HasSubstr("Ignoring ANDROID_EMU_MEDIA_HW_DECODE=yes"),
                                          HasSubstr("using 0"))));
    log.StartCapturingLogs();
    EXPECT_THAT(dev.initialize(emu.config()), absl_testing::IsOk());
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                ::testing::ElementsAre(
                        Eq("-device"),
                        ::testing::AllOf(HasSubstr("hw_video_decode=false"),
                                         HasSubstr("vaapi_device=/dev/dri/r\xc3\xa9nder,,D129"))));
    log.StopCapturingLogs();
}

TEST(AvdInfoDeviceTest, SnapshotsEnabledByDefaultAndVersionPassedToPlugin) {
    FakeEmulator emu;

    AvdInfoDevice dev(/*factory_boot=*/false);
    EXPECT_THAT(dev.initialize(emu.config()), absl_testing::IsOk());
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                ::testing::ElementsAre(
                        Eq("-device"),
                        ::testing::AllOf(::testing::HasSubstr("avdstart,"),
                                         ::testing::HasSubstr("snapshots_enabled=true"),
                                         ::testing::HasSubstr(absl::StrCat(
                                                 "snapshot_version=", kSnapshotVersion)))));
}

TEST(AvdInfoDeviceTest, NoSnapshotDisablesSnapshots) {
    AndroidOptions opts{};
    opts.no_snapshot = true;
    FakeEmulator emu(opts);

    AvdInfoDevice dev(/*factory_boot=*/false);
    EXPECT_THAT(dev.initialize(emu.config()), absl_testing::IsOk());
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                ::testing::ElementsAre(
                        Eq("-device"),
                        ::testing::AllOf(::testing::HasSubstr("avdstart,"),
                                         ::testing::HasSubstr("snapshots_enabled=false"))));
}

TEST(AvdInfoDeviceTest, NoSnapshotLoadOrSaveKeepsSnapshotsEnabled) {
    for (const bool load_only : {true, false}) {
        AndroidOptions opts{};
        if (load_only) {
            opts.no_snapshot_load = true;
        } else {
            opts.no_snapshot_save = true;
        }
        FakeEmulator emu(opts);

        AvdInfoDevice dev(/*factory_boot=*/false);
        EXPECT_THAT(dev.initialize(emu.config()), absl_testing::IsOk());
        EXPECT_THAT(dev.getQemuParameters(emu.config()),
                    ::testing::ElementsAre(
                            Eq("-device"),
                            ::testing::AllOf(::testing::HasSubstr("avdstart,"),
                                             ::testing::HasSubstr("snapshots_enabled=true"))));
    }
}

TEST(AvdInfoDeviceTest, SetsBuildFingerprint) {
    FakeEmulator emu;
    EXPECT_CALL(emu.mock_avd(), BuildFingerprint())
            .WillRepeatedly(
                    Return("google/sdk_gphone64_arm64/emu64a:15/AP3A/12345:userdebug/dev-keys"));

    AvdInfoDevice dev(/*factory_boot=*/false);
    EXPECT_THAT(dev.initialize(emu.config()), absl_testing::IsOk());
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                ::testing::ElementsAre(
                        Eq("-device"),
                        ::testing::HasSubstr("build_fingerprint=google/sdk_gphone64_arm64/"
                                             "emu64a:15/AP3A/12345:userdebug/dev-keys")));
}

// b/573235492: QEMU splits -device options on single commas, so an unescaped comma in the
// display name turned every fragment of the name into a separate avdstart property.
TEST(AvdInfoDeviceTest, EscapesCommasInDisplayName) {
    FakeEmulator emu;
    EXPECT_CALL(emu.mock_avd(), DisplayName())
            .WillRepeatedly(Return("°º¤ø,¸¸,ø¤º°`°º¤ø, UTF-8 ¸,ø¤°º¤ø,¸¸,ø¤º°`°º¤ø,¸"));
    EXPECT_CALL(emu.mock_avd(), Id()).WillRepeatedly(Return("avd-3808973207"));

    AvdInfoDevice dev(/*factory_boot=*/false);
    EXPECT_THAT(dev.initialize(emu.config()), absl_testing::IsOk());
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                ElementsAre(Eq("-device"),
                            ::testing::AllOf(
                                    Not(HasSubstr("avd_name=")),
                                    HasSubstr(",avd_display_name=°º¤ø,,¸¸,,ø¤º°`°º¤ø,, UTF-8 "
                                              "¸,,ø¤°º¤ø,,¸¸,,ø¤º°`°º¤ø,,¸,avd_id=avd-3808973207,"))));
}

TEST(AvdInfoDeviceTest, EscapesCommasInAvdDir) {
    FakeEmulator emu;
    EXPECT_CALL(emu.mock_avd(), GetContentPath())
            .WillRepeatedly(Return(fs::path("/home/Doe, Jane/.android/avd/test.avd")));

    AvdInfoDevice dev(/*factory_boot=*/false);
    EXPECT_THAT(dev.initialize(emu.config()), absl_testing::IsOk());
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                ElementsAre(Eq("-device"),
                            HasSubstr(",avd_dir=/home/Doe,, Jane/.android/avd/test.avd,")));
}

TEST(AvdInfoDeviceTest, EscapesCommasAndNonAsciiInTmpDir) {
    if (!android::base::System::IsUtf8CodePage()) {
        GTEST_SKIP() << "Requires active UTF-8 code page for non-ASCII paths";
    }
    FakeEmulator emu;
    emu.user_paths().tmp_directory = "/home/Doe, Jane/测试_🚀_é/tmp";

    AvdInfoDevice dev(/*factory_boot=*/false);
    EXPECT_THAT(dev.initialize(emu.config()), absl_testing::IsOk());
    EXPECT_THAT(dev.getQemuParameters(emu.config()),
                ElementsAre(Eq("-device"),
                            HasSubstr(",tmp_dir=/home/Doe,, Jane/测试_🚀_é/tmp,")));
}

namespace {

using ::goldfish::metrics::MetricsWriterType;

constexpr char kMetricsSessionId[] = "a10e1136-6d27-4274-a30c-89e569249f7b";

// Returns the QEMU parameters that AvdInfoDevice generates for `metrics_config`.
std::vector<std::string> GetQemuParametersWithMetrics(MetricsConfig metrics_config) {
    FakeEmulator emu;
    const EmulatorPorts ports{};
    const ChardevEndpoints chardev_endpoints{};
    const UserPaths user_paths{.tmp_directory = "/tmp/fake-emulator-tmp"};
    const AndroidOptions opts{};
    const EmulatorConfig config(ports, chardev_endpoints, std::move(metrics_config), user_paths,
                                emu.emulator_paths(), emu.mock_avd(), opts, emu.feature_flags(),
                                emu.gpu_selection(), std::nullopt, {});

    AvdInfoDevice dev(/*factory_boot=*/false);
    EXPECT_THAT(dev.initialize(config), absl_testing::IsOk());
    return dev.getQemuParameters(config);
}

}  // namespace

TEST(AvdInfoDeviceTest, EscapesCommasInMetricsFilePath) {
    EXPECT_THAT(GetQemuParametersWithMetrics(
                        {.session_id = kMetricsSessionId,
                         .writer_config = {.type = MetricsWriterType::kFile,
                                           .file_path = "/home/Doe, Jane/metrics.txt"}}),
                ElementsAre(Eq("-device"),
                            EndsWith(",metrics_file_path=/home/Doe,, Jane/metrics.txt")));
}

TEST(AvdInfoDeviceTest, EscapesCommasInMetricsSpoolDir) {
    EXPECT_THAT(GetQemuParametersWithMetrics(
                        {.session_id = kMetricsSessionId,
                         .writer_config = {.type = MetricsWriterType::kStudio,
                                           .studio_spool_dir = "/home/Doe, Jane/spool"}}),
                ElementsAre(Eq("-device"), EndsWith(",metrics_spool_dir=/home/Doe,, Jane/spool")));
}

TEST(AvdInfoDeviceTest, EscapesCommasInPlaystoreMetricsUrlAndUserId) {
    EXPECT_THAT(GetQemuParametersWithMetrics(
                        {.session_id = kMetricsSessionId,
                         .writer_config = {.type = MetricsWriterType::kPlaystore,
                                           .playstore_url = "https://example.com/log?a=1,2",
                                           .user_id = "user,1"}}),
                ElementsAre(Eq("-device"),
                            EndsWith(",metrics_playstore_url=https://example.com/log?a=1,,2,"
                                     "metrics_user_id=user,,1")));
}

namespace {

// Returns the avdstart properties that AvdInfoDevice generates for `opts` when the host timezone is
// `host_timezone`.
std::string GetAvdStartProperties(const AndroidOptions& opts,
                                  std::optional<std::string> host_timezone, bool factory_boot) {
    FakeEmulator emu;
    const EmulatorPorts ports{};
    const ChardevEndpoints chardev_endpoints{};
    const UserPaths user_paths{.tmp_directory = "/tmp/fake-emulator-tmp"};
    const EmulatorConfig config(ports, chardev_endpoints, MetricsConfig{}, user_paths,
                                emu.emulator_paths(), emu.mock_avd(), opts, emu.feature_flags(),
                                emu.gpu_selection(), std::move(host_timezone), {});

    AvdInfoDevice dev(factory_boot);
    EXPECT_THAT(dev.initialize(config), absl_testing::IsOk());
    const std::vector<std::string> params = dev.getQemuParameters(config);
    EXPECT_THAT(params, ElementsAre(Eq("-device"), StartsWith("avdstart,")));
    return params.back();
}

}  // namespace

TEST(AvdInfoDeviceTest, PassesHostTimezoneOnFactoryBoot) {
    EXPECT_THAT(GetAvdStartProperties(AndroidOptions{}, "Asia/Tokyo", /*factory_boot=*/true),
                HasSubstr(",timezone=Asia/Tokyo,"));
}

// The guest copies the timezone into persist.sys.timezone, which would replace the timezone
// selected in the guest (b/532790747).
TEST(AvdInfoDeviceTest, DoesNotPassHostTimezoneAfterFactoryBoot) {
    EXPECT_THAT(GetAvdStartProperties(AndroidOptions{}, "Asia/Tokyo", /*factory_boot=*/false),
                Not(HasSubstr(",timezone=")));
}

TEST(AvdInfoDeviceTest, PassesRequestedTimezoneOnEveryBoot) {
    std::string timezone = "America/New_York";
    const AndroidOptions opts{.timezone = timezone.data()};
    EXPECT_THAT(GetAvdStartProperties(opts, "Asia/Tokyo", /*factory_boot=*/false),
                HasSubstr(",timezone=America/New_York,"));
    EXPECT_THAT(GetAvdStartProperties(opts, "Asia/Tokyo", /*factory_boot=*/true),
                HasSubstr(",timezone=America/New_York,"));
}

TEST(AvdInfoDeviceTest, IgnoresRequestedTimezoneThatIsNotAZoneinfoName) {
    std::string timezone = "JST";
    const AndroidOptions opts{.timezone = timezone.data()};
    EXPECT_THAT(GetAvdStartProperties(opts, "Asia/Tokyo", /*factory_boot=*/false),
                Not(HasSubstr(",timezone=")));
    EXPECT_THAT(GetAvdStartProperties(opts, "Asia/Tokyo", /*factory_boot=*/true),
                HasSubstr(",timezone=Asia/Tokyo,"));
}

TEST(AvdInfoDeviceTest, OmitsUnknownHostTimezone) {
    EXPECT_THAT(GetAvdStartProperties(AndroidOptions{}, std::nullopt, /*factory_boot=*/true),
                Not(HasSubstr(",timezone=")));
}

TEST(AvdInfoDeviceTest, PassesHostTimezonePropertyOnEveryBoot) {
    EXPECT_THAT(GetAvdStartProperties(AndroidOptions{}, "Europe/Paris", /*factory_boot=*/false),
                ::testing::AllOf(Not(HasSubstr(",timezone=")),
                                 HasSubstr(",host_timezone=Europe/Paris,")));
    EXPECT_THAT(GetAvdStartProperties(AndroidOptions{}, "Europe/Paris", /*factory_boot=*/true),
                ::testing::AllOf(HasSubstr(",timezone=Europe/Paris,"),
                                 HasSubstr(",host_timezone=Europe/Paris,")));
}

TEST(AvdInfoDeviceTest, PassesHostTimezonePropertyAlongsideRequestedTimezone) {
    std::string timezone = "America/New_York";
    const AndroidOptions opts{.timezone = timezone.data()};
    EXPECT_THAT(GetAvdStartProperties(opts, "Europe/Paris", /*factory_boot=*/false),
                ::testing::AllOf(HasSubstr(",timezone=America/New_York,"),
                                 HasSubstr(",host_timezone=Europe/Paris,")));
    EXPECT_THAT(GetAvdStartProperties(opts, "Europe/Paris", /*factory_boot=*/true),
                ::testing::AllOf(HasSubstr(",timezone=America/New_York,"),
                                 HasSubstr(",host_timezone=Europe/Paris,")));
}

TEST(AvdInfoDeviceTest, OmitsEmptyOrUnknownHostTimezoneProperty) {
    EXPECT_THAT(GetAvdStartProperties(AndroidOptions{}, std::nullopt, /*factory_boot=*/false),
                Not(HasSubstr(",host_timezone=")));
    EXPECT_THAT(GetAvdStartProperties(AndroidOptions{}, "", /*factory_boot=*/false),
                Not(HasSubstr(",host_timezone=")));
}

TEST(AvdInfoDeviceTest, PassesMonitorAdbWhenEnabled) {
    std::string monitor_adb = "1";
    const AndroidOptions opts{.monitor_adb = monitor_adb.data()};
    EXPECT_THAT(GetAvdStartProperties(opts, std::nullopt, /*factory_boot=*/false),
                HasSubstr(",monitor_adb=true,"));
}

TEST(AvdInfoDeviceTest, PassesEscapedAndUnicodeLogcatOutputOnLegacyApi) {
    for (const std::string_view build_type : {"userdebug", "eng"}) {
        std::string logcat_path = "/tmp/测试_🚀_é/log,cat.txt";
        const AndroidOptions opts{.logcat_output = logcat_path.data()};
        FakeEmulator emu(opts);
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(30));
        EXPECT_CALL(emu.mock_avd(), BuildType()).WillRepeatedly(Return(std::string(build_type)));

        AvdInfoDevice dev(/*factory_boot=*/false);
        EXPECT_THAT(dev.initialize(emu.config()), absl_testing::IsOk());
        EXPECT_THAT(dev.getQemuParameters(emu.config()),
                    ElementsAre(Eq("-device"),
                                HasSubstr(",logcat_output=/tmp/测试_🚀_é/log,,cat.txt,")));
    }
}

TEST(AvdInfoDeviceTest, OmitsLogcatOutputOnModernApiOrUserBuildOrEmpty) {
    std::string logcat_path = "/tmp/logcat.txt";

    // API 31+ streams logcat through virtconsole forhvc1 rather than avdstart.
    {
        const AndroidOptions opts{.logcat_output = logcat_path.data()};
        FakeEmulator emu(opts);
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(31));
        EXPECT_CALL(emu.mock_avd(), BuildType()).WillRepeatedly(Return("userdebug"));

        AvdInfoDevice dev(/*factory_boot=*/false);
        EXPECT_THAT(dev.initialize(emu.config()), absl_testing::IsOk());
        EXPECT_THAT(dev.getQemuParameters(emu.config()),
                    ElementsAre(Eq("-device"), Not(HasSubstr("logcat_output="))));
    }

    // Legacy user (Play Store) images disable -logcat-output.
    {
        const AndroidOptions opts{.logcat_output = logcat_path.data()};
        FakeEmulator emu(opts);
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(30));
        EXPECT_CALL(emu.mock_avd(), BuildType()).WillRepeatedly(Return("user"));

        AvdInfoDevice dev(/*factory_boot=*/false);
        EXPECT_THAT(dev.initialize(emu.config()), absl_testing::IsOk());
        EXPECT_THAT(dev.getQemuParameters(emu.config()),
                    ElementsAre(Eq("-device"), Not(HasSubstr("logcat_output="))));
    }

    // Empty -logcat-output omits the property on legacy APIs.
    {
        std::string empty_path;
        const AndroidOptions opts{.logcat_output = empty_path.data()};
        FakeEmulator emu(opts);
        EXPECT_CALL(emu.mock_avd(), ApiLevel()).WillRepeatedly(Return(28));
        EXPECT_CALL(emu.mock_avd(), BuildType()).WillRepeatedly(Return("userdebug"));

        AvdInfoDevice dev(/*factory_boot=*/false);
        EXPECT_THAT(dev.initialize(emu.config()), absl_testing::IsOk());
        EXPECT_THAT(dev.getQemuParameters(emu.config()),
                    ElementsAre(Eq("-device"), Not(HasSubstr("logcat_output="))));
    }
}

}  // namespace android::goldfish::test
