// Copyright 2015 The Android Open Source Project
//
// This software is licensed under the terms of the GNU General Public
// License version 2, as published by the Free Software Foundation, and
// may be copied, distributed, and modified under those terms.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.

#include "android/goldfish/ini_file.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <fstream>
#include <limits>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "android/base/testing/test_system.h"
#include "android/base/testing/test_temp_dir.h"

namespace android::goldfish {

using base::StorageCapacity;
using std::endl;
using std::numeric_limits;
using std::string;
using std::unique_ptr;
using std::unordered_map;
using std::vector;

namespace {

class IniFileTest : public ::testing::Test {
  public:
    void SetUp() override {
        mTempDir = absl::make_unique<android::base::TestTempDir>("inifiletest");
        mIniFilePath = mTempDir->MakeSubPath("test.ini").c_str();
        mIni = absl::make_unique<IniFile>(mIniFilePath);
    }

    void TearDown() override {
        mIni.reset();
        mTempDir.reset();
    }

  protected:
    void writeIniFileData(const vector<string>& lines) {
        std::ofstream outFile(mIniFilePath, std::ios_base::out | std::ios_base::trunc);
        ASSERT_FALSE(outFile.fail());
        for (const auto& line : lines) {
            outFile << line << '\n';
        }
    }

    void verifyFileContents(const vector<string>& lines) {
        std::ifstream inFile(mIniFilePath);
        ASSERT_FALSE(inFile.fail());
        vector<string> fileLines;
        string line;
        while (std::getline(inFile, line)) {
            fileLines.push_back(line);
        }

        ASSERT_EQ(lines.size(), fileLines.size());
        for (size_t i = 0; i < lines.size(); ++i) {
            EXPECT_EQ(lines[i], fileLines[i]);
        }
    }

    // Verifies that the underlying file for |ini| is |updated| when
    // |writeIfChanged| is called.
    // Note that this changes |ini|. After this function is called, |ini| is
    // always
    // clean, and the data has been changed arbitrarily.
    void verifyFileUpdated(bool updated) {
        static int counter = 0;
        string key = "key" + std::to_string(counter++);
        vector<string> lines = {key + " = somevalue"};

        writeIniFileData(lines);
        EXPECT_TRUE(mIni->WriteIfChanged());
        EXPECT_TRUE(mIni->Read());

        // If the file was updated, then the new uniquely written data must have
        // disappeared, not otherwise.
        if (updated) {
            EXPECT_FALSE(mIni->HasKey(key));
        } else {
            EXPECT_TRUE(mIni->HasKey(key));
        }
    }

    unique_ptr<android::base::TestTempDir> mTempDir;
    fs::path mIniFilePath;
    unique_ptr<IniFile> mIni;
};

}  // namespace

TEST_F(IniFileTest, readWrite) {
    static const unordered_map<string, int> intData = {
        {"zeroInt", 0},
        {"positiveInt", 1},
        {"negativeInt", -1},
        {"maxInt", numeric_limits<int>::max()},
        {"minInt", numeric_limits<int>::min()},
        {"lowestInt", numeric_limits<int>::lowest()}};
    static const unordered_map<string, int64_t> int64Data = {
        {"zeroInt64", 0ULL},
        {"positiveInt64", 1ULL},
        {"negativeInt64", -1ULL},
        {"maxInt64", numeric_limits<int64_t>::max()},
        {"minInt64", numeric_limits<int64_t>::min()},
        {"lowestInt64", numeric_limits<int64_t>::lowest()}};
    static const unordered_map<string, double> doubleData = {
        {"zeroDouble", 0.0},
        {"positiveDouble", 1.5},
        {"negativeDouble", -1.5},
        {"maxDouble", numeric_limits<double>::max()},
        // minDouble fails because of rounding errors.
        // {"minDouble", numeric_limits<double>::min()},
        {"lowestDouble", numeric_limits<double>::lowest()}};

    // This doesn't actually test the format in which values are persisted.
    // But it does test that serialize-deserialize are consistent.
    static const unordered_map<string, bool> boolData = {{"trueKey", true}, {"falseKey", false}};
    static const unordered_map<string, StorageCapacity> diskSizeData = {
        {"ds0", 0ULL},         {"ds1000B", 1000ULL},     {"ds1K", 1024ULL},
        {"ds5k", 5 * 1024ULL}, {"ds1M", 1024 * 1024ULL}, {"ds3G", 3 * 1024 * 1024 * 1024ULL}};

    for (const auto& keyval : intData) {
        mIni->SetInt(keyval.first, keyval.second);
    }
    for (const auto& keyval : int64Data) {
        mIni->SetInt64(keyval.first, keyval.second);
    }
    for (const auto& keyval : doubleData) {
        mIni->SetDouble(keyval.first, keyval.second);
    }
    for (const auto& keyval : boolData) {
        mIni->SetBool(keyval.first, keyval.second);
    }
    for (const auto& keyval : diskSizeData) {
        mIni->SetDiskSize(keyval.first, keyval.second);
    }

    ASSERT_TRUE(mIni->Write());

    mIni = absl::make_unique<IniFile>(mIniFilePath);
    ASSERT_EQ(0, mIni->Size());
    ASSERT_TRUE(mIni->Read());
    EXPECT_EQ(static_cast<int>(intData.size() + int64Data.size() + doubleData.size() +
                               boolData.size() + diskSizeData.size()),
              mIni->Size());

    // Mix-up the order a bit.
    for (const auto& keyval : boolData) {
        EXPECT_TRUE(mIni->HasKey(keyval.first));
        EXPECT_EQ(keyval.second, mIni->GetBool(keyval.first, 99));
    }
    for (const auto& keyval : diskSizeData) {
        EXPECT_TRUE(mIni->HasKey(keyval.first));
        EXPECT_EQ(keyval.second, mIni->GetDiskSize(keyval.first, 99, StorageCapacity::Unit::kB));
    }
    for (const auto& keyval : int64Data) {
        EXPECT_TRUE(mIni->HasKey(keyval.first));
        EXPECT_EQ(keyval.second, mIni->GetInt64(keyval.first, 99));
    }
    for (const auto& keyval : intData) {
        EXPECT_TRUE(mIni->HasKey(keyval.first));
        EXPECT_EQ(keyval.second, mIni->GetInt(keyval.first, 99));
    }
    for (const auto& keyval : doubleData) {
        EXPECT_TRUE(mIni->HasKey(keyval.first));
        EXPECT_EQ(keyval.second, mIni->GetDouble(keyval.first, 99));
    }
}

TEST_F(IniFileTest, duplicateAndMissingKeys) {
    mIni->SetInt("int", 0);
    mIni->SetInt("int", 1);
    mIni->SetInt64("int64", 0ULL);
    mIni->SetInt64("int64", 1ULL);
    mIni->SetDouble("double", 0.0);
    mIni->SetDouble("double", 1.1);
    mIni->SetBool("bool", false);
    mIni->SetBool("bool", true);
    mIni->SetDiskSize("ds", StorageCapacity(0ULL));
    mIni->SetDiskSize("ds", StorageCapacity(1ULL));

    ASSERT_TRUE(mIni->Write());
    mIni = absl::make_unique<IniFile>(mIniFilePath);
    ASSERT_EQ(0, mIni->Size());
    ASSERT_TRUE(mIni->Read());
    EXPECT_NE(0, mIni->Size());

    EXPECT_EQ(1, mIni->GetInt("int", 99));
    EXPECT_EQ(1LL, mIni->GetInt64("int64", 99));
    EXPECT_EQ(1.1, mIni->GetDouble("double", 99));
    EXPECT_EQ(true, mIni->GetBool("bool", false));
    EXPECT_EQ(StorageCapacity(1ULL),
              mIni->GetDiskSize("ds", StorageCapacity(99ULL), StorageCapacity::Unit::kB));

    EXPECT_EQ(-11, mIni->GetInt("missing", -11));
    EXPECT_EQ(22LL, mIni->GetInt64("missing", 22LL));
    EXPECT_EQ(3.3, mIni->GetDouble("missing", 3.3));
    EXPECT_EQ(true, mIni->GetBool("missing", true));
    EXPECT_EQ(StorageCapacity(44ULL),
              mIni->GetDiskSize("missing", StorageCapacity(44ULL), StorageCapacity::Unit::kB));
}

TEST_F(IniFileTest, valueFormat) {
    static const vector<string> fileData = {
        "key1 = value with spaces", "key2 = value with trailing spaces  ",
        "key3 = \"value with redundant quotes\"", "keyAllSpaces =       "};
    writeIniFileData(fileData);

    ASSERT_TRUE(mIni->Read());
    EXPECT_EQ(fileData.size(), static_cast<size_t>(mIni->Size()));
    EXPECT_EQ("value with spaces", mIni->GetString("key1", ""));
    EXPECT_EQ("value with trailing spaces", mIni->GetString("key2", ""));
    EXPECT_EQ("\"value with redundant quotes\"", mIni->GetString("key3", ""));
    EXPECT_EQ("", mIni->GetString("keyAllSpaces", "nonemptydefault"));
}

TEST_F(IniFileTest, MakeValidValue) {
    EXPECT_EQ("%%", IniFile::MakeValidValue("%"));
    EXPECT_EQ("", IniFile::MakeValidValue(""));
    EXPECT_EQ("%%Hello%%", IniFile::MakeValidValue("%Hello%"));
    EXPECT_EQ("%%%%%%", IniFile::MakeValidValue("%%%"));
}

TEST_F(IniFileTest, environmentSubstitution) {
    android::base::TestSystem ts("/");
    ts.EnvSet("Hello", "World!");
    ts.EnvSet("Hallo", "Wereld!");
    ts.EnvSet("Gutentag", "Welt!");
    std::string UNKNOWN = "X_UNKNOWN_X";

    EXPECT_EQ("", android::base::System::Get()->EnvGet(UNKNOWN));
    EXPECT_EQ("World!", android::base::System::Get()->EnvGet("Hello"));

    static const vector<string> fileData = {"TEST = %%TEST%%",
                                            string("FOO = %").append(UNKNOWN).append("%")};

    writeIniFileData(fileData);

    const char* NON = "NOT_IN_THE_MAP";
    ASSERT_TRUE(mIni->Read());

    // Make sure substitution happens for something in the file.
    EXPECT_EQ("%TEST%", mIni->GetString("TEST", ""));

    // And for default values
    EXPECT_EQ("%HI%", mIni->GetString(NON, "%%HI%%"));
    EXPECT_EQ("%HI", mIni->GetString(NON, "%HI"));
    EXPECT_EQ("%%HI%%", mIni->GetString(NON, "%%%%HI%%%%"));
    EXPECT_EQ("", mIni->GetString(NON, ""));
    EXPECT_EQ("", mIni->GetString(NON, "%INVA%%LID_ENV_NAME%"));

    // Check that we can substitute all the environment variables.
    for (const auto& env : android::base::System::Get()->EnvGetAll()) {
        string name = env.substr(0, env.find_first_of('='));

        // Empty environment names??!
        if (name.empty()) continue;

        string escaped = string("%").append(name).append("%");
        string value = android::base::System::Get()->EnvGet(name);
        EXPECT_EQ(value, mIni->GetString(NON, escaped));

        escaped = string("%%HELLO%% %").append(name).append("%");
        string expect = string("%HELLO% ").append(value);
        EXPECT_EQ(expect, mIni->GetString(NON, escaped));

        escaped = string("%%%").append(name).append("%%%");
        expect = string("%").append(value).append("%");
        EXPECT_EQ(expect, mIni->GetString(NON, escaped));
    }

    // It should work with numbers too..
    android::base::System::Get()->EnvSet(UNKNOWN, "15.5");
    EXPECT_EQ(15.5, mIni->GetDouble("FOO", -1.2));
    android::base::System::Get()->EnvSet(UNKNOWN, "");

    android::base::System::Get()->EnvSet(UNKNOWN, "42");
    EXPECT_EQ(42, mIni->GetInt("FOO", 0));

    android::base::System::Get()->EnvSet(UNKNOWN, "true");
    EXPECT_EQ(true, mIni->GetBool("FOO", false));
}

TEST_F(IniFileTest, readMalformedFile) {
    static const int defaultInt = -99;
    static const vector<string> fileData = {
        "a = 5",
        "; This comment will be skipped",
        "  b = 4",
        "   # So will this: irrelevant ; and #",
        "c=43",
        "d= 37malformedint,otherwiseOK",
        "This is actually malformed, and will be skipped with warning",
        " d = 45.6 now this becomes malformed here",
        "d = 43 ; hanging comments are not supported.",
        " ee = 546",
        "f=\"56\"",
        "f32ASDF_-.dfae3=1",
        "90=KeyMustStartWithAlpha",
        "a9%0=KeyCanNotContainPercent",
        ""};
    static const unordered_map<string, int> validEntries = {{"a", 5},
                                                            {"b", 4},
                                                            {"c", 43},
                                                            {"d", defaultInt},
                                                            {"ee", 546},
                                                            {"f", defaultInt},
                                                            {"f32ASDF_-.dfae3", 1}};

    writeIniFileData(fileData);

    ASSERT_TRUE(mIni->Read());
    EXPECT_EQ(validEntries.size(), static_cast<size_t>(mIni->Size()));
    for (const auto& keyval : validEntries) {
        EXPECT_TRUE(mIni->HasKey(keyval.first));
        EXPECT_EQ(keyval.second, mIni->GetInt(keyval.first, defaultInt));
    }
}

static void formatToLines(vector<string>* lines, const unordered_map<string, string>& dataMap) {
    for (const auto& keyval : dataMap) {
        lines->push_back(keyval.first + " = " + keyval.second);
    }
}

TEST_F(IniFileTest, boolFormat) {
    static const unordered_map<string, string> validTrues = {
        {"true1", "yes"}, {"true2", "YES"}, {"true3", "true"}, {"true4", "TRUE"}, {"true5", "1"}};
    static const unordered_map<string, string> validFalses = {{"false1", "no"},
                                                              {"false2", "NO"},
                                                              {"false3", "false"},
                                                              {"flase4", "FALSE"},
                                                              {"false5", "0"}};
    static const unordered_map<string, string> invalidTrues = {{"true12", "blah"},
                                                               {"true13", "\"1\""}};
    static const unordered_map<string, string> invalidFalses = {{"false12", "blah"},
                                                                {"false13", "\"0\""}};

    vector<string> lines;
    formatToLines(&lines, validTrues);
    formatToLines(&lines, invalidTrues);
    formatToLines(&lines, validFalses);
    formatToLines(&lines, invalidFalses);
    writeIniFileData(lines);

    ASSERT_TRUE(mIni->Read());
    EXPECT_EQ(lines.size(), static_cast<size_t>(mIni->Size()));
    for (const auto& keyval : validTrues) {
        EXPECT_TRUE(mIni->HasKey(keyval.first));
        EXPECT_TRUE(mIni->GetBool(keyval.first, false));
    }
    for (const auto& keyval : validFalses) {
        EXPECT_TRUE(mIni->HasKey(keyval.first));
        EXPECT_FALSE(mIni->GetBool(keyval.first, true));
    }
    for (const auto& keyval : invalidTrues) {
        // The keyval exists, it's just not a valid bool value.
        EXPECT_TRUE(mIni->HasKey(keyval.first));
        EXPECT_FALSE(mIni->GetBool(keyval.first, false));
    }
    for (const auto& keyval : invalidFalses) {
        // The keyval exists, it's just not a valid bool value.
        EXPECT_TRUE(mIni->HasKey(keyval.first));
        EXPECT_TRUE(mIni->GetBool(keyval.first, true));
    }
}

TEST_F(IniFileTest, diskSizeFormat) {
    static const unordered_map<string, string> validDiskSizes = {
        {"ThirtyB", "30"},  {"OneKilo", "1k"}, {"FiveKilo", "5K"}, {"OneMega", "1m"},
        {"FiveMega", "5M"}, {"OneGiga", "1g"}, {"FiveGiga", "5G"}};
    static const unordered_map<string, string> invalidDiskSizes = {
        {"WrongUnit", "30hertz"},
        {"FractionalNumber", "2.14142135423"},
        {"FractionalKilo", "3.14K"},
        {"smiley_really", ";-)"}};

    vector<string> lines;
    formatToLines(&lines, validDiskSizes);
    formatToLines(&lines, invalidDiskSizes);
    writeIniFileData(lines);

    ASSERT_TRUE(mIni->Read());
    EXPECT_EQ(lines.size(), static_cast<size_t>(mIni->Size()));
    EXPECT_EQ(StorageCapacity(30ULL),
              mIni->GetDiskSize("ThirtyB", StorageCapacity(99), StorageCapacity::Unit::kB));
    EXPECT_EQ(StorageCapacity(1024ULL),
              mIni->GetDiskSize("OneKilo", 99, StorageCapacity::Unit::kB));
    EXPECT_EQ(StorageCapacity(1024 * 1024ULL),
              mIni->GetDiskSize("OneMega", 99, StorageCapacity::Unit::kB));
    EXPECT_EQ(StorageCapacity(1024 * 1024 * 1024ULL),
              mIni->GetDiskSize("OneGiga", 99, StorageCapacity::Unit::kB));
    EXPECT_EQ(StorageCapacity(5 * 1024ULL),
              mIni->GetDiskSize("FiveKilo", 99, StorageCapacity::Unit::kB));
    EXPECT_EQ(StorageCapacity(5 * 1024 * 1024ULL),
              mIni->GetDiskSize("FiveMega", 99, StorageCapacity::Unit::kB));
    EXPECT_EQ(StorageCapacity(5 * 1024 * 1024 * 1024ULL),
              mIni->GetDiskSize("FiveGiga", 99, StorageCapacity::Unit::kB));

    EXPECT_EQ(StorageCapacity(99ULL),
              mIni->GetDiskSize("WrongUnit", StorageCapacity(99), StorageCapacity::Unit::kB));
    EXPECT_EQ(StorageCapacity(99ULL), mIni->GetDiskSize("FractionalNumber", StorageCapacity(99),
                                                        StorageCapacity::Unit::kB));
    EXPECT_EQ(StorageCapacity(99ULL),
              mIni->GetDiskSize("FractionalKilo", StorageCapacity(99), StorageCapacity::Unit::kB));
    EXPECT_EQ(StorageCapacity(99ULL),
              mIni->GetDiskSize("smiley_really", StorageCapacity(99), StorageCapacity::Unit::kB));
}

TEST_F(IniFileTest, diskSizeWithDefaultUnit) {
    using base::operator""_B;
    using base::operator""_GiB;
    using base::operator""_KiB;
    using base::operator""_MiB;
    using base::operator""_TiB;

    static const unordered_map<string, string> entries = {
        {"BareMiB", "2048"},    {"ZeroVal", "0"},     {"WithB", "1024B"},      {"WithK", "512K"},
        {"WithLowerM", "256m"}, {"WithMB", "512MB"},  {"WithG", "4G"},         {"WithGiB", "6GiB"},
        {"WithT", "1T"},        {"Negative", "-512"}, {"Invalid", "4GBextra"},
    };
    vector<string> lines;
    formatToLines(&lines, entries);
    writeIniFileData(lines);

    ASSERT_TRUE(mIni->Read());
    EXPECT_EQ(2048_MiB, mIni->GetDiskSize("BareMiB", 99_MiB, StorageCapacity::Unit::kMiB));
    EXPECT_EQ(0_B, mIni->GetDiskSize("ZeroVal", 99_MiB, StorageCapacity::Unit::kMiB));
    EXPECT_EQ(1024_B, mIni->GetDiskSize("WithB", 99_MiB, StorageCapacity::Unit::kMiB));
    EXPECT_EQ(512_KiB, mIni->GetDiskSize("WithK", 99_MiB, StorageCapacity::Unit::kMiB));
    EXPECT_EQ(256_MiB, mIni->GetDiskSize("WithLowerM", 99_MiB, StorageCapacity::Unit::kMiB));
    EXPECT_EQ(512_MiB, mIni->GetDiskSize("WithMB", 99_MiB, StorageCapacity::Unit::kMiB));
    EXPECT_EQ(4_GiB, mIni->GetDiskSize("WithG", 99_MiB, StorageCapacity::Unit::kMiB));
    EXPECT_EQ(6_GiB, mIni->GetDiskSize("WithGiB", 99_MiB, StorageCapacity::Unit::kMiB));
    EXPECT_EQ(1_TiB, mIni->GetDiskSize("WithT", 99_MiB, StorageCapacity::Unit::kMiB));
    EXPECT_EQ(99_MiB, mIni->GetDiskSize("Negative", 99_MiB, StorageCapacity::Unit::kMiB));
    EXPECT_EQ(99_MiB, mIni->GetDiskSize("Invalid", 99_MiB, StorageCapacity::Unit::kMiB));
    EXPECT_EQ(99_MiB, mIni->GetDiskSize("Missing", 99_MiB, StorageCapacity::Unit::kMiB));

    // GetInt remains strictly integer-only and does not parse unit suffixes.
    EXPECT_EQ(2048, mIni->GetInt("BareMiB", -1));
    EXPECT_EQ(-1, mIni->GetInt("WithG", -1));
}

TEST_F(IniFileTest, discardEmpty) {
    mIni->SetString("nonEmpty", "someValue");
    mIni->SetString("empty", "");

    ASSERT_TRUE(mIni->Write());
    mIni = absl::make_unique<IniFile>(mIniFilePath);
    ASSERT_EQ(0, mIni->Size());
    ASSERT_TRUE(mIni->Read());
    EXPECT_EQ(2, mIni->Size());
    EXPECT_EQ("someValue", mIni->GetString("nonEmpty", "defaultString"));
    EXPECT_EQ("", mIni->GetString("empty", "defaultString"));

    EXPECT_TRUE(mIni->WriteDiscardingEmpty());
    mIni = absl::make_unique<IniFile>(mIniFilePath);
    ASSERT_EQ(0, mIni->Size());
    ASSERT_TRUE(mIni->Read());
    EXPECT_EQ(1, mIni->Size());
    EXPECT_EQ("someValue", mIni->GetString("nonEmpty", "defaultString"));
    EXPECT_EQ("defaultString", mIni->GetString("empty", "defaultString"));
}

TEST_F(IniFileTest, writeIfChanged) {
    // Initially, we must treat the object as dirty.
    // Hence, we'll clear the lines we'd written previously.
    mIni = absl::make_unique<IniFile>(mIniFilePath);
    verifyFileUpdated(true);

    mIni->Write();
    // Now we consider the object as clean, so write shouldn't modify the
    // underlying file.
    verifyFileUpdated(false);

    // Now let's change the data.
    mIni->SetString("random", "yippeeee");
    verifyFileUpdated(true);
    verifyFileUpdated(false);

    mIni->Read();
    // No changes, so write shouldn't do anything.
    verifyFileUpdated(false);
    // But resetting the file path means we should flush.
    mIni->SetBackingFile(mIniFilePath);
    verifyFileUpdated(true);
}

TEST_F(IniFileTest, noBackingFile) {
    mIni = absl::make_unique<IniFile>(std::filesystem::path{});
    ASSERT_FALSE(mIni->Read());

    mIni->SetBackingFile(mIniFilePath);
    ASSERT_FALSE(mIni->Read());
    ASSERT_TRUE(mIni->Write());
    ASSERT_TRUE(mIni->Read());
}

TEST_F(IniFileTest, iterator) {
    mIni->SetString("firstKey", "firstValue");
    mIni->SetString("secondKey", "secondValue");

    // Const iterators, also verify order.
    const IniFile& cIni = *mIni;
    vector<string> keys = {"firstKey", "secondKey"};
    ASSERT_EQ(keys.size(), static_cast<size_t>(mIni->Size()));
    size_t i = 0;
    for (const auto& [key, value] : cIni) {
        EXPECT_EQ(keys[i], key);
        ++i;
    }
}

TEST_F(IniFileTest, diskFileOrder) {
    vector<string> lines = {
        "first = some valid value", "second line is invalid",    "; Third line is a comment",
        "fourth = is valid",        "# Fifth is also a comment", "",
        ";Sixth was a comment",     "3p0 = is an invalid key",   "lets = finish with valid"};
    vector<string> rewritten_lines = {"first = some valid value",
                                      "; Third line is a comment",
                                      "fourth = is valid",
                                      "# Fifth is also a comment",
                                      "",
                                      ";Sixth was a comment",
                                      "lets = finish with valid"};

    writeIniFileData(lines);
    ASSERT_TRUE(mIni->Read());
    ASSERT_TRUE(mIni->Write());
    verifyFileContents(rewritten_lines);

    // This is order independent. Let's try the reverse
    std::reverse(std::begin(lines), std::end(lines));
    std::reverse(std::begin(rewritten_lines), std::end(rewritten_lines));
    writeIniFileData(lines);
    ASSERT_TRUE(mIni->Read());
    ASSERT_TRUE(mIni->Write());
    verifyFileContents(rewritten_lines);

    // Extra keys are appended to the file.
    mIni->SetString("extraKey", "extraValue");
    ASSERT_TRUE(mIni->Write());
    rewritten_lines.push_back("extraKey = extraValue");
    verifyFileContents(rewritten_lines);

    // Test order of iteration in this complicated case.
    // Remember we reversed the lines.
    vector<string> keys = {"lets", "fourth", "first", "extraKey"};
    ASSERT_EQ(keys.size(), static_cast<size_t>(mIni->Size()));
    size_t i = 0;
    for (const auto& [key, value] : *mIni) {
        EXPECT_EQ(keys[i], key);
        ++i;
    }
}

TEST_F(IniFileTest, strDefaultValues) {
    ASSERT_EQ(0, mIni->Size());
    EXPECT_TRUE(mIni->GetBool("missingKey", "yes"));
    EXPECT_FALSE(mIni->GetBool("missingKey", "no"));
}

TEST_F(IniFileTest, makeValidKey) {
    EXPECT_STREQ("_key", IniFile::MakeValidKey("key").c_str());
    EXPECT_STREQ("_", IniFile::MakeValidKey("").c_str());
    EXPECT_STREQ("_.3D", IniFile::MakeValidKey("=").c_str());
    EXPECT_STREQ("_a.20sign.20.23", IniFile::MakeValidKey("a sign #").c_str());
    EXPECT_STREQ("_some.20number.2010.20within",
                 IniFile::MakeValidKey("some number 10 within").c_str());
}

TEST(IniFileTest2, parseInMemory) {
    static const char data[] =
            R"(key1=val1
key2=1011
key3=false
)";

    IniFile ini(std::filesystem::path{});
    ASSERT_TRUE(ini.ReadFromMemory(data));
    EXPECT_STREQ("", ini.GetBackingFile().string().c_str());

    ASSERT_EQ(3, ini.Size());
    EXPECT_STREQ("val1", ini.GetString("key1", "").c_str());
    EXPECT_EQ(1011, ini.GetInt64("key2", 1));
    EXPECT_FALSE(ini.GetBool("key3", true));

    IniFile ini2(data, sizeof(data) - 1);
    ASSERT_EQ(3, ini2.Size());
}

}  // namespace android::goldfish
