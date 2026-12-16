/*
 * Copyright (C) 2024 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "semver.hpp"

#include <core/common/types/common.hpp>

namespace aos::semver {

/***********************************************************************************************************************
 * Static
 **********************************************************************************************************************/

namespace {

/***********************************************************************************************************************
 * Consts
 **********************************************************************************************************************/

constexpr auto cMaxNumIdentifiers = 8;
constexpr auto cMaxNumConstraints = 8;
constexpr auto cMaxConstraintLen  = cVersionLen + 8;
const char*    cAllowedChars      = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ-";
const char*    cNumericChars      = "0123456789";

/***********************************************************************************************************************
 * Private
 **********************************************************************************************************************/

bool IsNumericIdentifier(const String& identifier)
{
    for (const auto ch : identifier) {
        auto isNumeric = false;

        for (size_t i = 0; i < sizeof(cNumericChars); i++) {
            if (ch == cNumericChars[i]) {
                isNumeric = true;
                break;
            }
        }

        if (!isNumeric) {
            return false;
        }
    }

    return true;
}

Error ValidateChars(const String& identifier, const char* allowedChars)
{
    for (const auto ch : identifier) {
        auto allowed = false;

        for (size_t i = 0; i < strlen(allowedChars); i++) {
            if (ch == allowedChars[i]) {
                allowed = true;
                break;
            }
        }

        if (!allowed) {
            return ErrorEnum::eInvalidArgument;
        }
    }

    return ErrorEnum::eNone;
}

Error GetIdentifiers(String& version, Array<String>& identifiers)
{
    identifiers.Clear();

    size_t identPos = 0;
    auto   pos      = version.begin();
    Error  err;

    while (true) {
        Tie(identPos, err) = version.FindSubstr(identPos, ".");
        if (err.IsNone()) {
            version[identPos] = '\0';
            identPos++;
        }

        if (auto pushErr = identifiers.PushBack(pos); !pushErr.IsNone()) {
            return pushErr;
        }

        if (!err.IsNone()) {
            if (!err.Is(ErrorEnum::eNotFound)) {
                return err;
            } else {
                return ErrorEnum::eNone;
            }
        }

        pos = version.begin() + identPos;
    }
}

Error ValidateNumericIdentifier(const String& identifier)
{
    if (auto err = ValidateChars(identifier, cNumericChars); !err.IsNone()) {
        return err;
    }

    if (identifier.IsEmpty()) {
        return ErrorEnum::eInvalidArgument;
    }

    if (identifier.Size() > 1 && identifier[0] == '0') {
        return ErrorEnum::eInvalidArgument;
    }

    return ErrorEnum::eNone;
}

Error ValidateStrIdentifier(const String& identifier)
{
    if (auto err = ValidateChars(identifier, cAllowedChars); !err.IsNone()) {
        return err;
    }

    if (identifier.IsEmpty()) {
        return ErrorEnum::eInvalidArgument;
    }

    return ErrorEnum::eNone;
}

Error ValidateBasePart(String& version)
{
    StaticArray<String, cMaxNumIdentifiers> identifiers;

    if (auto err = GetIdentifiers(version, identifiers); !err.IsNone()) {
        return err;
    }

    if (identifiers.IsEmpty() || identifiers.Size() > 3) {
        return ErrorEnum::eInvalidArgument;
    }

    for (const auto& identifier : identifiers) {
        if (auto err = ValidateNumericIdentifier(identifier); !err.IsNone()) {
            return err;
        }
    }

    return ErrorEnum::eNone;
}

Error ValidatePrereleasePart(String& version)
{
    StaticArray<String, cMaxNumIdentifiers> identifiers;

    if (auto err = GetIdentifiers(version, identifiers); !err.IsNone()) {
        return err;
    }

    for (const auto& identifier : identifiers) {
        if (IsNumericIdentifier(identifier)) {
            if (auto err = ValidateNumericIdentifier(identifier); !err.IsNone()) {
                return err;
            }
        } else {
            if (auto err = ValidateStrIdentifier(identifier); !err.IsNone()) {
                return err;
            }
        }
    }

    return ErrorEnum::eNone;
}

Error ValidateMetadataPart(String& version)
{
    StaticArray<String, cMaxNumIdentifiers> identifiers;

    if (auto err = GetIdentifiers(version, identifiers); !err.IsNone()) {
        return err;
    }

    for (const auto& identifier : identifiers) {
        if (auto err = ValidateStrIdentifier(identifier); !err.IsNone()) {
            return err;
        }
    }

    return ErrorEnum::eNone;
}

Error SplitVersion(String& version, String& basePart, String& prereleasePart, String& metadataPart)
{
    size_t prereleasePos = 0;
    size_t metadataPos   = 0;
    Error  err;

    Tie(prereleasePos, err) = version.FindSubstr(0, "-");
    Tie(metadataPos, err)   = version.FindSubstr(0, "+");

    if (prereleasePos < version.Size()) {
        version[prereleasePos] = '\0';
        prereleasePos++;
    }

    if (metadataPos < version.Size()) {
        version[metadataPos] = '\0';
        metadataPos++;
    }

    basePart.Rebind(version.CStr());
    prereleasePart.Rebind(version.CStr() + prereleasePos);
    metadataPart.Rebind(version.CStr() + metadataPos);

    return ErrorEnum::eNone;
}

RetWithError<int32_t> CompareNumericIdentifiers(const String& identifier1, const String& identifier2)
{
    auto result1 = identifier1.ToUint64();
    if (!result1.mError.IsNone()) {
        return {0, result1.mError};
    }

    auto result2 = identifier2.ToUint64();
    if (!result2.mError.IsNone()) {
        return {0, result2.mError};
    }

    if (result1.mValue < result2.mValue) {
        return {-1, ErrorEnum::eNone};
    }

    if (result1.mValue > result2.mValue) {
        return {1, ErrorEnum::eNone};
    }

    return {0, ErrorEnum::eNone};
}

RetWithError<int32_t> CompareStrIdentifiers(const String& identifier1, const String& identifier2)
{
    if (identifier1 < identifier2) {
        return {-1, ErrorEnum::eNone};
    }

    if (identifier1 > identifier2) {
        return {1, ErrorEnum::eNone};
    }

    return {0, ErrorEnum::eNone};
}

RetWithError<int32_t> CompareBaseParts(String& version1, String& version2)
{
    StaticArray<String, cMaxNumIdentifiers> identifiers1;
    StaticArray<String, cMaxNumIdentifiers> identifiers2;

    if (auto err = GetIdentifiers(version1, identifiers1); !err.IsNone()) {
        return {0, err};
    }

    if (identifiers1.IsEmpty() || identifiers1.Size() > 3) {
        return {0, ErrorEnum::eInvalidArgument};
    }

    if (auto err = GetIdentifiers(version2, identifiers2); !err.IsNone()) {
        return {0, err};
    }

    if (identifiers2.IsEmpty() || identifiers2.Size() > 3) {
        return {0, ErrorEnum::eInvalidArgument};
    }

    for (size_t i = 0; i < Min(identifiers1.Size(), identifiers2.Size()); i++) {
        if (auto result = CompareNumericIdentifiers(identifiers1[i], identifiers2[i]);
            !result.mError.IsNone() || result.mValue != 0) {
            return result;
        }
    }

    if (identifiers1.Size() < identifiers2.Size()) {
        return {-1, ErrorEnum::eNone};
    }

    if (identifiers1.Size() > identifiers2.Size()) {
        return {1, ErrorEnum::eNone};
    }

    return {0, ErrorEnum::eNone};
}

RetWithError<int32_t> ComparePrereleaseParts(String& version1, String& version2)
{
    StaticArray<String, cMaxNumIdentifiers> identifiers1;
    StaticArray<String, cMaxNumIdentifiers> identifiers2;

    if (auto err = GetIdentifiers(version1, identifiers1); !err.IsNone()) {
        return {0, err};
    }

    if (auto err = GetIdentifiers(version2, identifiers2); !err.IsNone()) {
        return {0, err};
    }

    for (size_t i = 0; i < Min(identifiers1.Size(), identifiers2.Size()); i++) {
        auto isNumeric1 = IsNumericIdentifier(identifiers1[i]);
        auto isNumeric2 = IsNumericIdentifier(identifiers2[i]);

        if (isNumeric1 && !isNumeric2) {
            return {-1, ErrorEnum::eNone};
        }

        if (isNumeric2 && !isNumeric1) {
            return {1, ErrorEnum::eNone};
        }

        if (isNumeric1 && isNumeric2) {
            if (auto result = CompareNumericIdentifiers(identifiers1[i], identifiers2[i]);
                !result.mError.IsNone() || result.mValue != 0) {
                return result;
            }
        }

        if (auto result = CompareStrIdentifiers(identifiers1[i], identifiers2[i]);
            !result.mError.IsNone() || result.mValue != 0) {
            return result;
        }
    }

    if (identifiers1.Size() < identifiers2.Size()) {
        return {-1, ErrorEnum::eNone};
    }

    if (identifiers1.Size() > identifiers2.Size()) {
        return {1, ErrorEnum::eNone};
    }

    return {0, ErrorEnum::eNone};
}

enum class ConstraintOperator {
    eEqual,
    eGreater,
    eGreaterOrEqual,
    eLess,
    eLessOrEqual,
};

struct Constraint {
    ConstraintOperator        mOperator {};
    StaticString<cVersionLen> mVersion;
};

using ConstraintArray = StaticArray<Constraint, cMaxNumConstraints>;

Error ParseConstraint(const String& str, Constraint& constraint)
{
    struct OperatorInfo {
        const char*        mPrefix;
        ConstraintOperator mOperator;
    };

    // Two-char operators go first, so ">=" is not parsed as ">".
    const OperatorInfo cOperators[] = {
        {"==", ConstraintOperator::eEqual},
        {">=", ConstraintOperator::eGreaterOrEqual},
        {"<=", ConstraintOperator::eLessOrEqual},
        {">", ConstraintOperator::eGreater},
        {"<", ConstraintOperator::eLess},
    };

    StaticString<cMaxConstraintLen> tmpStr;

    if (auto err = tmpStr.Assign(str); !err.IsNone()) {
        return err;
    }

    (void)tmpStr.Trim(" ");

    for (const auto& op : cOperators) {
        auto prefixLen = strlen(op.mPrefix);

        if (strncmp(tmpStr.CStr(), op.mPrefix, prefixLen) != 0) {
            continue;
        }

        if (auto err = constraint.mVersion.Assign(String(tmpStr.CStr() + prefixLen)); !err.IsNone()) {
            return err;
        }

        (void)constraint.mVersion.Trim(" ");
        constraint.mOperator = op.mOperator;

        return ValidateSemver(constraint.mVersion);
    }

    return ErrorEnum::eInvalidArgument;
}

Error ParseRange(const String& range, ConstraintArray& constraints)
{
    constraints.Clear();

    if (range.IsEmpty()) {
        return ErrorEnum::eNone;
    }

    StaticArray<StaticString<cMaxConstraintLen>, cMaxNumConstraints> items;

    if (auto err = range.Split(items, ','); !err.IsNone()) {
        return err;
    }

    for (const auto& item : items) {
        if (auto err = constraints.EmplaceBack(); !err.IsNone()) {
            return err;
        }

        if (auto err = ParseConstraint(item, constraints.Back()); !err.IsNone()) {
            return err;
        }
    }

    return ErrorEnum::eNone;
}

bool IsConstraintSatisfied(ConstraintOperator op, int32_t compareResult)
{
    switch (op) {
    case ConstraintOperator::eEqual:
        return compareResult == 0;

    case ConstraintOperator::eGreater:
        return compareResult > 0;

    case ConstraintOperator::eGreaterOrEqual:
        return compareResult >= 0;

    case ConstraintOperator::eLess:
        return compareResult < 0;

    case ConstraintOperator::eLessOrEqual:
        return compareResult <= 0;
    }

    return false;
}

RetWithError<bool> IsPrerelease(const String& version)
{
    StaticString<cVersionLen> tmpVersion;
    String                    basePart;
    String                    prereleasePart;
    String                    metadataPart;

    if (auto err = tmpVersion.Assign(version); !err.IsNone()) {
        return {false, err};
    }

    if (auto err = SplitVersion(tmpVersion, basePart, prereleasePart, metadataPart); !err.IsNone()) {
        return {false, err};
    }

    return {!prereleasePart.IsEmpty(), ErrorEnum::eNone};
}

} // namespace

/***********************************************************************************************************************
 * Public
 **********************************************************************************************************************/

Error ValidateSemver(const String& version)
{
    StaticString<cVersionLen> tmpVersion(version);
    String                    basePart;
    String                    prereleasePart;
    String                    metadataPart;

    if (auto err = SplitVersion(tmpVersion, basePart, prereleasePart, metadataPart); !err.IsNone()) {
        return err;
    }

    if (auto err = ValidateBasePart(basePart); !err.IsNone()) {
        return err;
    }

    if (!prereleasePart.IsEmpty()) {
        if (auto err = ValidatePrereleasePart(prereleasePart); !err.IsNone()) {
            return err;
        }
    }

    if (!metadataPart.IsEmpty()) {
        if (auto err = ValidateMetadataPart(metadataPart); !err.IsNone()) {
            return err;
        }
    }

    return ErrorEnum::eNone;
}

RetWithError<int32_t> CompareSemver(const String& version1, const String& version2)
{
    if (auto err = ValidateSemver(version1); !err.IsNone()) {
        return {0, err};
    }

    if (auto err = ValidateSemver(version2); !err.IsNone()) {
        return {0, err};
    }

    StaticString<cVersionLen> tmpVersion1(version1);
    StaticString<cVersionLen> tmpVersion2(version2);
    String                    basePart1;
    String                    prereleasePart1;
    String                    metadataPart1;
    String                    basePart2;
    String                    prereleasePart2;
    String                    metadataPart2;

    if (auto err = SplitVersion(tmpVersion1, basePart1, prereleasePart1, metadataPart1); !err.IsNone()) {
        return {0, err};
    }

    if (auto err = SplitVersion(tmpVersion2, basePart2, prereleasePart2, metadataPart2); !err.IsNone()) {
        return {0, err};
    }

    if (auto result = CompareBaseParts(basePart1, basePart2); !result.mError.IsNone() || result.mValue != 0) {
        return result;
    }

    if (!prereleasePart1.IsEmpty() && prereleasePart2.IsEmpty()) {
        return {-1, ErrorEnum::eNone};
    }

    if (prereleasePart1.IsEmpty() && !prereleasePart2.IsEmpty()) {
        return {1, ErrorEnum::eNone};
    }

    if (prereleasePart1.IsEmpty() && prereleasePart2.IsEmpty()) {
        return {0, ErrorEnum::eNone};
    }

    return ComparePrereleaseParts(prereleasePart1, prereleasePart2);
}

Error ValidateSemverRange(const String& range)
{
    ConstraintArray constraints;

    return ParseRange(range, constraints);
}

RetWithError<bool> MatchSemverRange(const String& version, const String& range, bool allowPrerelease)
{
    if (auto err = ValidateSemver(version); !err.IsNone()) {
        return {false, err};
    }

    ConstraintArray constraints;

    if (auto err = ParseRange(range, constraints); !err.IsNone()) {
        return {false, err};
    }

    auto [isPrerelease, err] = IsPrerelease(version);
    if (!err.IsNone()) {
        return {false, err};
    }

    auto hasExactConstraint = constraints.ContainsIf(
        [](const Constraint& constraint) { return constraint.mOperator == ConstraintOperator::eEqual; });

    if (isPrerelease && !allowPrerelease && !hasExactConstraint) {
        return {false, ErrorEnum::eNone};
    }

    for (const auto& constraint : constraints) {
        auto [result, compareErr] = CompareSemver(version, constraint.mVersion);
        if (!compareErr.IsNone()) {
            return {false, compareErr};
        }

        if (!IsConstraintSatisfied(constraint.mOperator, result)) {
            return {false, ErrorEnum::eNone};
        }
    }

    return {true, ErrorEnum::eNone};
}

} // namespace aos::semver
