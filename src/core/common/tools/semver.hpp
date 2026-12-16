/*
 * Copyright (C) 2024 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef AOS_CORE_COMMON_TOOLS_SEMVER_HPP_
#define AOS_CORE_COMMON_TOOLS_SEMVER_HPP_

#include "string.hpp"

namespace aos::semver {

/**
 * Validates semantic version.
 *
 * @param version version to validate.
 * @return Error.
 */
Error ValidateSemver(const String& version);

/**
 * Compares two semantic versions.
 *
 * @param version1 first version.
 * @param version2 second version.
 * @return RetWithError<int>.
 */
RetWithError<int32_t> CompareSemver(const String& version1, const String& version2);

/**
 * Validates semantic version range.
 *
 * Range is a comma separated list of constraints, each constraint is an operator (==, >=, >, <=, <) followed by a
 * semantic version, e.g. ">=1.0.0,<2.0.0". Empty range matches any version.
 *
 * @param range version range to validate.
 * @return Error.
 */
Error ValidateSemverRange(const String& range);

/**
 * Checks if semantic version matches version range.
 *
 * The version matches if it satisfies all range constraints. Pre-release version matches only if allowPrerelease is
 * set or the range contains an exact version constraint (==).
 *
 * @param version version to check.
 * @param range version range.
 * @param allowPrerelease allow pre-release versions to match.
 * @return RetWithError<bool>.
 */
RetWithError<bool> MatchSemverRange(const String& version, const String& range, bool allowPrerelease = false);

} // namespace aos::semver

#endif
