/*
 * Copyright (C) 2024 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <gtest/gtest.h>

#include <core/common/tools/semver.hpp>

namespace aos::semver {

/***********************************************************************************************************************
 * Tests
 **********************************************************************************************************************/

TEST(SemverTest, ValidateSemver)
{
    struct TestData {
        String mVersion;
        Error  err;
    };

    std::vector<TestData> testData = {
        {"1.0.0", ErrorEnum::eNone},
        {"2.0.0-alpha.2", ErrorEnum::eNone},
        {"2.0.0-beta.3", ErrorEnum::eNone},
        {"1.0.0-beta+exp.sha.5114f85", ErrorEnum::eNone},
        {"01.0.0", ErrorEnum::eInvalidArgument},
        {"01.0.0.12", ErrorEnum::eInvalidArgument},
        {"1.0.0-01.2.3", ErrorEnum::eInvalidArgument},
        {"1.0.a", ErrorEnum::eInvalidArgument},
        {"1..0", ErrorEnum::eInvalidArgument},
        {"1.0.0.0", ErrorEnum::eInvalidArgument},
        {"1.0.0-al@pha", ErrorEnum::eInvalidArgument},
        {"1.0.0-alpha..1", ErrorEnum::eInvalidArgument},
        {"1.0.0-a.b.c.d.e.f.g.h.i", ErrorEnum::eNoMemory},
        {"1.0.0+meta@data", ErrorEnum::eInvalidArgument},
        {"1.0.0+meta..data", ErrorEnum::eInvalidArgument},
        {"1.0.0+a.b.c.d.e.f.g.h.i", ErrorEnum::eNoMemory},
    };

    for (const auto& data : testData) {
        EXPECT_EQ(ValidateSemver(data.mVersion), data.err);
    }
}

TEST(SemverTest, CompareSemver)
{
    struct TestData {
        String            mVersion1;
        String            mVersion2;
        RetWithError<int> mResult;
    };

    std::vector<TestData> testData = {
        {"1.0.0", "1.0.0", 0},
        {"1.0.1", "1.0.0", 1},
        {"1.0.0", "1.0.1", -1},
        {"1.0.0", "1.0.0-beta", 1},
        {"1.0.0-alpha", "1.0.0", -1},
        {"1.0.0-beta", "1.0.0-beta", 0},
        {"1.0.0-alpha", "1.0.0-beta", -1},
        {"1.0.0-alpha", "1.0.0-alpha.1", -1},
        {"1.0.0-alpha.1", "1.0.0-alpha.beta", -1},
        {"1.0.0-alpha.beta+0123", "1.0.0-alpha.beta+fdda", 0},
        {"1.0", "1.0.0", -1},
        {"1.0.0", "1.0", 1},
        {"1.0.0-beta", "1.0.0-alpha", 1},
        {"1.0.0-alpha.1", "1.0.0-alpha", 1},
        {"1.0.0-1", "1.0.0-alpha", -1},
        {"1.0.0-alpha", "1.0.0-1", 1},
        {"1.0.0-1", "1.0.0-2", -1},
        {"1.0.0-2", "1.0.0-1", 1},
        {"1.0.0-1.2", "1.0.0-1.2", 0},
        {"01.0.0", "1.0.0", {0, ErrorEnum::eInvalidArgument}},
        {"1.0.0", "01.0.0", {0, ErrorEnum::eInvalidArgument}},
    };

    for (const auto& data : testData) {
        EXPECT_EQ(CompareSemver(data.mVersion1, data.mVersion2), data.mResult);
    }
}

TEST(SemverTest, ValidateSemverRange)
{
    struct TestData {
        String mRange;
        Error  mErr;
    };

    std::vector<TestData> testData = {
        {"", ErrorEnum::eNone},
        {"==1.0.0", ErrorEnum::eNone},
        {">=1.0.0,<2.0.0", ErrorEnum::eNone},
        {" >= 1.0.0 , < 2.0.0 ", ErrorEnum::eNone},
        {">1.0.0-alpha,<=2.0.0", ErrorEnum::eNone},
        {"==2.0.0-beta1", ErrorEnum::eNone},
        {"1.0.0", ErrorEnum::eInvalidArgument},
        {"=1.0.0", ErrorEnum::eInvalidArgument},
        {"!=1.0.0", ErrorEnum::eInvalidArgument},
        {">=", ErrorEnum::eInvalidArgument},
        {">=01.0.0", ErrorEnum::eInvalidArgument},
        {">=1.0.0,,<2.0.0", ErrorEnum::eInvalidArgument},
        {">=1.0.0;<2.0.0", ErrorEnum::eInvalidArgument},
        {">1,>2,>3,>4,>5,>6,>7,>8,>9", ErrorEnum::eNoMemory},
    };

    for (const auto& data : testData) {
        EXPECT_EQ(ValidateSemverRange(data.mRange), data.mErr) << data.mRange.CStr();
    }
}

TEST(SemverTest, MatchSemverRange)
{
    struct TestData {
        String             mVersion;
        String             mRange;
        bool               mAllowPrerelease;
        RetWithError<bool> mResult;
    };

    std::vector<TestData> testData = {
        {"1.0.0", "", false, true},
        {"1.0.0-beta1", "", false, false},
        {"1.0.0-beta1", "", true, true},
        {"1.0.0", ">=1.0.0,<2.0.0", false, true},
        {"1.5.3", ">=1.0.0,<2.0.0", false, true},
        {"2.0.0", ">=1.0.0,<2.0.0", false, false},
        {"0.9.9", ">=1.0.0,<2.0.0", false, false},
        {"1.1.0-beta1", ">=1.0.0,<2.0.0", false, false},
        {"1.1.0-beta1", ">=1.0.0,<2.0.0", true, true},
        {"2.0.0-alpha1", ">=1.0.0,<2.0.0", true, true},
        {"2.0.0-alpha1", ">=2.0.0-alpha1,<3.0.0", true, true},
        {"2.0.0-alpha1", ">=2.0.0-alpha1,<3.0.0", false, false},
        {"1.0.0", ">1.0.0", false, false},
        {"1.0.1", ">1.0.0", false, true},
        {"1.0.0", "<=1.0.0", false, true},
        {"1.0.1", "<=1.0.0", false, false},
        {"1.0.0", "==1.0.0", false, true},
        {"1.0.1", "==1.0.0", false, false},
        {"1.0.0-beta1", "==1.0.0-beta1", false, true},
        {"1.0.0-beta2", "==1.0.0-beta1", true, false},
        {"1.0.0+build1", "==1.0.0", false, true},
        {"01.0.0", ">=1.0.0", false, {false, ErrorEnum::eInvalidArgument}},
        {"1.0.0", "1.0.0", false, {false, ErrorEnum::eInvalidArgument}},
    };

    for (const auto& data : testData) {
        EXPECT_EQ(MatchSemverRange(data.mVersion, data.mRange, data.mAllowPrerelease), data.mResult)
            << data.mVersion.CStr() << " " << data.mRange.CStr() << " " << data.mAllowPrerelease;
    }
}

} // namespace aos::semver
