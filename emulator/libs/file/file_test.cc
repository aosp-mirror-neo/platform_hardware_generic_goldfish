#include "goldfish/file/file.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <system_error>
#include <utility>

#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>

#include "goldfish/file/scoped_fd.h"
#endif

#include "absl/base/log_severity.h"
#include "absl/cleanup/cleanup.h"
#include "absl/log/scoped_mock_log.h"
#include "absl/status/status_matchers.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"

#include "android/base/eintr_wrapper.h"
#include "android/base/testing/test_temp_dir.h"

#define EXPECT_OK(x) EXPECT_THAT(x, absl_testing::IsOk())

namespace android::base {

TEST(File, pathIsDir) {
    TestTempDir tempDir("path_opts");
    EXPECT_FALSE(file::is_dir(tempDir.Path() / "foo"));
    EXPECT_FALSE(file::is_dir(tempDir.Path() / "foo/"));
#ifdef _WIN32
    EXPECT_FALSE(file::is_dir(tempDir.Path() / "foo\\"));
#endif

    EXPECT_TRUE(tempDir.MakeSubDir("foo"));

    EXPECT_TRUE(file::is_dir(tempDir.Path() / "foo"));
    EXPECT_TRUE(file::is_dir(tempDir.Path() / "foo/"));
#ifdef _WIN32
    EXPECT_TRUE(file::is_dir(tempDir.Path() / "foo\\"));
#endif
}

TEST(File, pathOperations) {
    TestTempDir tempDir("path_opts");
    auto fooPath = tempDir.Path() / "foo";

    EXPECT_FALSE(file::exists(fooPath));
    EXPECT_FALSE(file::is_file(fooPath));
    EXPECT_FALSE(file::is_dir(fooPath));
    EXPECT_FALSE(file::can_read(fooPath));
    EXPECT_FALSE(file::can_write(fooPath));
    EXPECT_FALSE(file::can_exec(fooPath));
    EXPECT_THAT(file::file_size(fooPath), absl_testing::StatusIs(absl::StatusCode::kInternal));

    EXPECT_OK(file::touch(tempDir.Path() / "foo"));

    EXPECT_TRUE(file::exists(fooPath));
    EXPECT_TRUE(file::is_file(fooPath));
    EXPECT_FALSE(file::is_dir(fooPath));

    // NOTE: Windows doesn't have 'execute' permission bits.
    // Any readable file can be executed. Also any writable file
    // is readable.
    EXPECT_FALSE(HANDLE_EINTR(chmod(fooPath.string().c_str(), S_IRUSR | S_IWUSR | S_IXUSR)));
    EXPECT_TRUE(file::can_read(fooPath));
    EXPECT_TRUE(file::can_write(fooPath));
    EXPECT_TRUE(file::can_exec(fooPath));

    EXPECT_FALSE(HANDLE_EINTR(chmod(fooPath.string().c_str(), S_IRUSR)));
    EXPECT_TRUE(file::can_read(fooPath));
    EXPECT_FALSE(file::can_write(fooPath));
#ifdef _WIN32
    EXPECT_TRUE(file::can_exec(fooPath));
#else
    EXPECT_FALSE(file::can_exec(fooPath));
#endif

    EXPECT_FALSE(HANDLE_EINTR(chmod(fooPath.string().c_str(), S_IWUSR)));
#ifdef _WIN32
    EXPECT_TRUE(file::can_read(fooPath));
    EXPECT_TRUE(file::can_write(fooPath));
    EXPECT_TRUE(file::can_exec(fooPath));
#else
    EXPECT_FALSE(file::can_read(fooPath));
    EXPECT_TRUE(file::can_write(fooPath));
    EXPECT_FALSE(file::can_exec(fooPath));
#endif

    EXPECT_FALSE(HANDLE_EINTR(chmod(fooPath.string().c_str(), S_IXUSR)));
#ifdef _WIN32
    EXPECT_TRUE(file::can_read(fooPath));
#else
    EXPECT_FALSE(file::can_read(fooPath));
#endif
    EXPECT_FALSE(file::can_write(fooPath));
    EXPECT_TRUE(file::can_exec(fooPath));

    EXPECT_FALSE(HANDLE_EINTR(chmod(fooPath.string().c_str(), S_IRUSR | S_IWUSR)));
    EXPECT_TRUE(file::can_read(fooPath));
    EXPECT_TRUE(file::can_write(fooPath));
#ifdef _WIN32
    EXPECT_TRUE(file::can_exec(fooPath));
#else
    EXPECT_FALSE(file::can_exec(fooPath));
#endif

    EXPECT_FALSE(HANDLE_EINTR(chmod(fooPath.string().c_str(), S_IRUSR | S_IXUSR)));
    EXPECT_TRUE(file::can_read(fooPath));
    EXPECT_FALSE(file::can_write(fooPath));
    EXPECT_TRUE(file::can_exec(fooPath));

    EXPECT_FALSE(HANDLE_EINTR(chmod(fooPath.string().c_str(), S_IWUSR | S_IXUSR)));
#ifdef _WIN32
    EXPECT_TRUE(file::can_read(fooPath));
#else
    EXPECT_FALSE(file::can_read(fooPath));
#endif
    EXPECT_TRUE(file::can_write(fooPath));
    EXPECT_TRUE(file::can_exec(fooPath));

    EXPECT_THAT(file::file_size(fooPath), absl_testing::IsOkAndHolds(0U));

    std::ofstream fooFile(fooPath);
    ASSERT_TRUE(bool(fooFile));
    fooFile << "Some non-zero data";
    fooFile.close();
    EXPECT_THAT(file::file_size(fooPath), absl_testing::IsOkAndHolds(18U));

    // Test file deletion
    EXPECT_OK(file::rm(fooPath));
    EXPECT_THAT(file::file_size(fooPath), absl_testing::StatusIs(absl::StatusCode::kInternal));
}

TEST(File, scanDirEntriesWithFullPaths) {
    static const char* const kExpected[] = {"fifth", "first", "fourth", "second", "sixth", "third"};
    static const char* const kInput[] = {"first", "second", "third", "fourth", "fifth", "sixth"};
    const size_t kCount = 6;

    TestTempDir myDir("scanDirEntriesFull");
    for (size_t n = 0; n < kCount; ++n) {
        file::touch(myDir.Path() / kInput[n]).IgnoreError();
    }

    auto entries = file::scan_dir(myDir.Path());

    ASSERT_EQ(kCount, entries.size());
    for (size_t n = 0; n < kCount; ++n) {
        EXPECT_EQ(myDir.Path() / kExpected[n], entries[n]) << "#" << n;
    }

    EXPECT_TRUE(file::scan_dir(myDir.Path() / "does_not_exist").empty());
}

TEST(File, scanDirEntriesReportsTypesWithoutFollowingSymlinksAndPropagatesErrors) {
    TestTempDir tmpdir("scanDirEntriesTyped");
    const fs::path root = tmpdir.Path() / "测试_🚀_é";
    const fs::path sub_dir = root / "b_dir";
    const fs::path nested_file = sub_dir / "nested.txt";
    const fs::path top_file = root / "a_file.txt";
    ASSERT_THAT(file::mkdir_recursive(sub_dir, 0755), absl_testing::IsOk());
    ASSERT_THAT(file::touch(top_file), absl_testing::IsOk());
    ASSERT_THAT(file::touch(nested_file), absl_testing::IsOk());

#ifndef _WIN32
    const fs::path dangling_link = root / "c_dangling_link";
    const fs::path dir_link = root / "d_dir_link";
    ASSERT_EQ(HANDLE_EINTR(::symlink("/nonexistent_target_path", dangling_link.c_str())), 0);
    ASSERT_EQ(HANDLE_EINTR(::symlink(sub_dir.c_str(), dir_link.c_str())), 0);
#endif

    const auto shallow = file::scan_dir_entries(root);
    ASSERT_THAT(shallow, absl_testing::IsOk());
#ifndef _WIN32
    const std::vector<file::DirEntry> expected_shallow = {
        {.path = top_file, .type = fs::file_type::regular},
        {.path = sub_dir, .type = fs::file_type::directory},
        {.path = dangling_link, .type = fs::file_type::symlink},
        {.path = dir_link, .type = fs::file_type::symlink},
    };
#else
    const std::vector<file::DirEntry> expected_shallow = {
        {.path = top_file, .type = fs::file_type::regular},
        {.path = sub_dir, .type = fs::file_type::directory},
    };
#endif
    EXPECT_EQ(*shallow, expected_shallow);

    const auto recursive = file::scan_dir_entries_recursive(root, true, true);
    ASSERT_THAT(recursive, absl_testing::IsOk());
#ifndef _WIN32
    // Directory symlinks are reported as symlinks and not traversed a second time.
    const std::vector<file::DirEntry> expected_recursive = {
        {.path = top_file, .type = fs::file_type::regular},
        {.path = sub_dir, .type = fs::file_type::directory},
        {.path = nested_file, .type = fs::file_type::regular},
        {.path = dangling_link, .type = fs::file_type::symlink},
        {.path = dir_link, .type = fs::file_type::symlink},
    };
#else
    const std::vector<file::DirEntry> expected_recursive = {
        {.path = top_file, .type = fs::file_type::regular},
        {.path = sub_dir, .type = fs::file_type::directory},
        {.path = nested_file, .type = fs::file_type::regular},
    };
#endif
    EXPECT_EQ(*recursive, expected_recursive);

    EXPECT_THAT(file::scan_dir_entries(root / "does_not_exist"),
                absl_testing::StatusIs(absl::StatusCode::kInternal));
    EXPECT_THAT(file::scan_dir_entries(top_file),
                absl_testing::StatusIs(absl::StatusCode::kInternal));
    EXPECT_THAT(file::scan_dir_entries_recursive(root / "does_not_exist", true, true),
                absl_testing::StatusIs(absl::StatusCode::kInternal));
    EXPECT_THAT(file::scan_dir_entries_recursive(top_file, true, true),
                absl_testing::StatusIs(absl::StatusCode::kInternal));

    // When `check_links` is false, entries omit `symlink_status` and leave `type` as `none`.
    const auto untyped = file::scan_dir_entries(root, /*check_links=*/false);
    ASSERT_THAT(untyped, absl_testing::IsOk());
    ASSERT_EQ(untyped->size(), expected_shallow.size());
    for (size_t i = 0; i < untyped->size(); ++i) {
        EXPECT_EQ((*untyped)[i],
                  (file::DirEntry{.path = expected_shallow[i].path, .type = fs::file_type::none}));
        EXPECT_NE((*untyped)[i], expected_shallow[i]);
    }
}

#ifndef _WIN32
TEST(File, scanDirEntriesAndScanDirBestEffortVsStrictPermissions) {
    if (::geteuid() == 0) {
        GTEST_SKIP() << "POSIX permission checks do not fail under root.";
    }

    TestTempDir tmpdir("scanDirPerms");
    const fs::path root = tmpdir.Path() / "测试_🚀_é";
    const fs::path unreadable_sub = root / "a_unreadable_dir";
    const fs::path readable_sub = root / "b_readable_dir";
    const fs::path readable_file = readable_sub / "ok.txt";
    const fs::path unsearchable_dir = tmpdir.Path() / "unsearchable_dir";
    const fs::path unstatable_file = unsearchable_dir / "entry.txt";

    ASSERT_THAT(file::mkdir_recursive(unreadable_sub, 0755), absl_testing::IsOk());
    ASSERT_THAT(file::touch(unreadable_sub / "secret.txt"), absl_testing::IsOk());
    ASSERT_THAT(file::mkdir_recursive(readable_sub, 0755), absl_testing::IsOk());
    ASSERT_THAT(file::touch(readable_file), absl_testing::IsOk());
    ASSERT_THAT(file::mkdir_recursive(unsearchable_dir, 0755), absl_testing::IsOk());
    ASSERT_THAT(file::touch(unstatable_file), absl_testing::IsOk());

    absl::Cleanup restore_perms = [&] {
        file::chmod(unreadable_sub, 0755).IgnoreError();
        file::chmod(unsearchable_dir, 0755).IgnoreError();
    };
    ASSERT_THAT(file::chmod(unreadable_sub, 0000), absl_testing::IsOk());
    // Read-only without execute bit allows `opendir`/`readdir` but fails `lstat` on children.
    ASSERT_THAT(file::chmod(unsearchable_dir, 0400), absl_testing::IsOk());

    // Strict recursive scan fails on unreadable subdirectory; best-effort skips it.
    EXPECT_THAT(file::scan_dir_entries_recursive(root, /*check_links=*/true, /*strict=*/true),
                absl_testing::StatusIs(absl::StatusCode::kInternal));
    const auto best_effort_recursive =
            file::scan_dir_entries_recursive(root, /*check_links=*/true, /*strict=*/false);
    ASSERT_THAT(best_effort_recursive, absl_testing::IsOk());
    const std::vector<file::DirEntry> expected_best_effort = {
        {.path = unreadable_sub, .type = fs::file_type::directory},
        {.path = readable_sub, .type = fs::file_type::directory},
        {.path = readable_file, .type = fs::file_type::regular},
    };
    EXPECT_EQ(*best_effort_recursive, expected_best_effort);
    EXPECT_EQ(file::scan_dir_recursive(root),
              (std::vector<fs::path>{unreadable_sub, readable_sub, readable_file}));

    // Strict link-checking fails when `symlink_status` gets EACCES; best-effort logs a warning
    // and skips; `scan_dir` (`check_links = false`) lists the entry without `lstat`.
    EXPECT_THAT(file::scan_dir_entries(unsearchable_dir, /*check_links=*/true, /*strict=*/true),
                absl_testing::StatusIs(absl::StatusCode::kInternal));
    {
        absl::ScopedMockLog mock_log(absl::MockLogDefault::kIgnoreUnexpected);
        EXPECT_CALL(mock_log, Log(absl::LogSeverity::kWarning, ::testing::_,
                                  ::testing::HasSubstr("Failed to stat:")))
                .Times(1);
        mock_log.StartCapturingLogs();
        const auto skipped =
                file::scan_dir_entries(unsearchable_dir, /*check_links=*/true, /*strict=*/false);
        mock_log.StopCapturingLogs();
        ASSERT_THAT(skipped, absl_testing::IsOk());
        EXPECT_TRUE(skipped->empty());
    }
    EXPECT_EQ(file::scan_dir(unsearchable_dir), (std::vector<fs::path>{unstatable_file}));
}
#endif

TEST(File, cpFile) {
    const android::base::TestTempDir tmpdir("CpFile");
    const fs::path existing = tmpdir.Path() / "existing";
    const fs::path missing = tmpdir.Path() / "missing";
    const fs::path src = tmpdir.Path() / "src";

    {
        std::ofstream f(existing);
        ASSERT_TRUE(f);
        f << "existing";
    }
    {
        std::ofstream f(src);
        ASSERT_TRUE(f);
        f << "src";
    }

    EXPECT_THAT(file::cp_file(src, missing, /*overwrite=*/false), absl_testing::IsOk());
    EXPECT_THAT(file::read_whole_file(missing, false), absl_testing::IsOkAndHolds("src"));

    EXPECT_THAT(file::cp_file(src, existing, /*overwrite=*/false),
                absl_testing::StatusIs(absl::StatusCode::kInternal));
    EXPECT_THAT(file::read_whole_file(existing, false), absl_testing::IsOkAndHolds("existing"));

    EXPECT_THAT(file::cp_file(src, existing, /*overwrite=*/true), absl_testing::IsOk());
    EXPECT_THAT(file::read_whole_file(existing, false), absl_testing::IsOkAndHolds("src"));
}

TEST(File, mvFileOverwritesExisting) {
    const android::base::TestTempDir tmpdir("MvFileOverwrites");
    const fs::path dst = tmpdir.Path() / "dst";
    const fs::path src = tmpdir.Path() / "src";

    {
        std::ofstream f(dst);
        ASSERT_TRUE(f);
        f << "old";
    }
    {
        std::ofstream f(src);
        ASSERT_TRUE(f);
        f << "new_content";
    }

    EXPECT_THAT(file::mv_file(src, dst), absl_testing::IsOk());
    EXPECT_FALSE(file::exists(src));
    EXPECT_THAT(file::read_whole_file(dst, false), absl_testing::IsOkAndHolds("new_content"));
}

TEST(File, freeSpaceAndDiskPressureLimit) {
    EXPECT_EQ(file::kDiskPressureLimit, 2_GiB);

    const android::base::TestTempDir tmpdir("FreeSpace");
    const fs::path unicode_dir = tmpdir.Path() / "测试_🚀_é";
    ASSERT_THAT(file::mkdir_recursive(unicode_dir, 0755), absl_testing::IsOk());

    const absl::StatusOr<StorageCapacity> space = file::free_space(unicode_dir);
    ASSERT_THAT(space, absl_testing::IsOk());
    EXPECT_GT(space->Bytes(), 0U);
    EXPECT_LT(space->Bytes(), static_cast<std::uintmax_t>(-1));

    EXPECT_THAT(file::free_space(unicode_dir / "non_existent_subpath"),
                absl_testing::StatusIs(absl::StatusCode::kInternal));
}

TEST(File, readSymlink) {
    const android::base::TestTempDir tmpdir("ReadSymlink");
    const fs::path unicode_dir = tmpdir.Path() / "测试_🚀_é";
    ASSERT_THAT(file::mkdir_recursive(unicode_dir, 0755), absl_testing::IsOk());

    const fs::path target_file = unicode_dir / "target_测试.txt";
    ASSERT_THAT(file::touch(target_file), absl_testing::IsOk());

    EXPECT_THAT(file::read_symlink(unicode_dir / "missing_link"),
                absl_testing::StatusIs(absl::StatusCode::kInternal));
    EXPECT_THAT(file::read_symlink(target_file),
                absl_testing::StatusIs(absl::StatusCode::kInternal));

#ifndef _WIN32
    const fs::path link_path = unicode_dir / "link_🚀";
    ASSERT_EQ(HANDLE_EINTR(::symlink(target_file.c_str(), link_path.c_str())), 0);
    EXPECT_TRUE(file::is_link(link_path));
    EXPECT_THAT(file::read_symlink(link_path), absl_testing::IsOkAndHolds(target_file));
#endif
}

TEST(File, lastWriteTimeMatchesSystemClock) {
    const TestTempDir tmpdir("LastWriteTime");
    const fs::path unicode_dir = tmpdir.Path() / "测试_🚀_é";
    ASSERT_THAT(file::mkdir_recursive(unicode_dir, 0755), absl_testing::IsOk());

    const fs::path target_file = unicode_dir / "mtime_测试.txt";
    EXPECT_THAT(file::last_write_time(target_file),
                absl_testing::StatusIs(absl::StatusCode::kInternal));

    const absl::Time before_touch = absl::Now();
    ASSERT_THAT(file::touch(target_file), absl_testing::IsOk());
    const absl::Time after_touch = absl::Now();

    const absl::StatusOr<absl::Time> fresh_mtime = file::last_write_time(target_file);
    ASSERT_THAT(fresh_mtime, absl_testing::IsOk());
    EXPECT_GE(*fresh_mtime, before_touch - absl::Seconds(5));
    EXPECT_LE(*fresh_mtime, after_touch + absl::Seconds(5));

    std::error_code ec;
    fs::last_write_time(target_file, fs::file_time_type::clock::now() - std::chrono::seconds(120),
                        ec);
    ASSERT_FALSE(ec) << ec.message();

    const absl::StatusOr<absl::Time> backdated_mtime = file::last_write_time(target_file);
    ASSERT_THAT(backdated_mtime, absl_testing::IsOk());
    const absl::Time now = absl::Now();
    EXPECT_LE(*backdated_mtime, now - absl::Seconds(90));
    EXPECT_GE(*backdated_mtime, now - absl::Seconds(180));
}

TEST(File, creationTimeOnFileAndDirectory) {
    const TestTempDir tmpdir("CreationTime");
    const absl::Time before_create = absl::Now();
    const fs::path unicode_dir = tmpdir.Path() / "测试_🚀_é";
    ASSERT_THAT(file::mkdir_recursive(unicode_dir, 0755), absl_testing::IsOk());

    const fs::path target_file = unicode_dir / "created_测试.txt";
    EXPECT_THAT(file::creation_time(target_file),
                absl_testing::StatusIs(absl::StatusCode::kNotFound));

    ASSERT_THAT(file::touch(target_file), absl_testing::IsOk());
    const absl::Time after_create = absl::Now();

    for (const fs::path& p : {unicode_dir, target_file}) {
        const absl::StatusOr<absl::Time> ctime = file::creation_time(p);
#if !defined(_WIN32) && !defined(__APPLE__)
        if (absl::IsUnimplemented(ctime.status())) {
            continue;
        }
#endif
        ASSERT_THAT(ctime, absl_testing::IsOk()) << p;
        EXPECT_GE(*ctime, before_create - absl::Seconds(5));
        EXPECT_LE(*ctime, after_create + absl::Seconds(5));
    }

    // Advancing mtime into the future must not advance file birth time.
    std::error_code ec;
    fs::last_write_time(target_file, fs::file_time_type::clock::now() + std::chrono::seconds(120),
                        ec);
    ASSERT_FALSE(ec) << ec.message();
    if (const absl::StatusOr<absl::Time> ctime = file::creation_time(target_file); ctime.ok()) {
        EXPECT_LE(*ctime, after_create + absl::Seconds(5));
    }
}

#ifndef _WIN32
TEST(File, scopedFdClosesAndMovesHandle) {
    file::ScopedFd empty;
    EXPECT_FALSE(empty.ok());
    EXPECT_EQ(empty.get(), -1);

    int pipe_fds[2] = {-1, -1};
    ASSERT_EQ(::pipe(pipe_fds), 0);
    const int read_raw = pipe_fds[0];
    const int write_raw = pipe_fds[1];

    {
        file::ScopedFd read_fd(read_raw);
        file::ScopedFd write_fd(write_raw);
        EXPECT_TRUE(read_fd.ok());
        EXPECT_EQ(read_fd.get(), read_raw);
        ASSERT_GE(::fcntl(read_raw, F_GETFD), 0);
        ASSERT_GE(::fcntl(write_raw, F_GETFD), 0);

        file::ScopedFd moved = std::move(read_fd);
        EXPECT_FALSE(read_fd.ok());
        EXPECT_EQ(moved.get(), read_raw);
        EXPECT_GE(::fcntl(read_raw, F_GETFD), 0);
    }

    errno = 0;
    EXPECT_EQ(::fcntl(read_raw, F_GETFD), -1);
    EXPECT_EQ(errno, EBADF);
    errno = 0;
    EXPECT_EQ(::fcntl(write_raw, F_GETFD), -1);
    EXPECT_EQ(errno, EBADF);
}
#endif

TEST(File, openAppendCreatesAppendsAndHandlesNonAsciiAndErrors) {
    const TestTempDir tmpdir("OpenAppend");
    const fs::path unicode_dir = tmpdir.Path() / "测试_🚀_é";
    ASSERT_THAT(file::mkdir_recursive(unicode_dir, 0755), absl_testing::IsOk());
    const fs::path log_file = unicode_dir / "append_测试.log";

    {
        auto stream = file::open_append(log_file, /*binary=*/true);
        ASSERT_THAT(stream, absl_testing::IsOk());
        **stream << "line1\r\n";
        (*stream)->flush();
        ASSERT_TRUE(**stream);
    }

    {
        auto stream = file::open_append(log_file, /*binary=*/true);
        ASSERT_THAT(stream, absl_testing::IsOk());
        const char bytes[] = {'a', '\0', 'b', '\n'};
        (*stream)->write(bytes, sizeof(bytes));
        (*stream)->flush();
        ASSERT_TRUE(**stream);
    }

    const std::string expected = std::string("line1\r\n") + std::string("a\0b\n", 4);
    EXPECT_THAT(file::read_whole_file(log_file, /*binary=*/true),
                absl_testing::IsOkAndHolds(expected));

    // Missing parent directory and directory paths fail cleanly.
    const fs::path missing_path = unicode_dir / "missing_dir" / "out.log";
    EXPECT_THAT(file::open_append(missing_path, /*binary=*/true).status(),
                absl_testing::StatusIs(absl::StatusCode::kUnavailable,
                                       std::string("Failed to open file for appending: ") +
                                               missing_path.string()));
    EXPECT_THAT(file::open_append(unicode_dir, /*binary=*/true).status(),
                absl_testing::StatusIs(
                        absl::StatusCode::kUnavailable,
                        std::string("Failed to open file for appending: ") + unicode_dir.string()));
}

}  // namespace android::base
