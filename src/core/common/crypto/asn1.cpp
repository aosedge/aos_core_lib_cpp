/*
 * Copyright (C) 2025 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "itf/asn1.hpp"

namespace aos::crypto::asn1 {

RetWithError<StaticString<cTimeStrLen>> ConvertTimeToASN1Str(const Time& time)
{
    int32_t day   = 0;
    int32_t month = 0;
    int32_t year  = 0;
    int32_t hour  = 0;
    int32_t min   = 0;
    int32_t sec   = 0;

    auto err = time.GetDate(&day, &month, &year);
    if (!err.IsNone()) {
        return {{}, err};
    }

    err = time.GetTime(&hour, &min, &sec);
    if (!err.IsNone()) {
        return {{}, err};
    }

    StaticString<cTimeStrLen> result;

    (void)result.Format("%04d%02d%02d%02d%02d%02dZ", year, month, day, hour, min, sec);

    return {result, ErrorEnum::eNone};
}

} // namespace aos::crypto::asn1
