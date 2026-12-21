/*
 * Copyright (C) 2026 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef AOS_CORE_CM_TESTS_MOCKS_STATUSHANDLERMOCK_HPP_
#define AOS_CORE_CM_TESTS_MOCKS_STATUSHANDLERMOCK_HPP_

#include <gmock/gmock.h>

#include <core/cm/statushandler/itf/sender.hpp>
#include <core/cm/statushandler/itf/statushandler.hpp>

namespace aos::cm::statushandler {

/**
 * CM instance status handler mock.
 */
class HandlerMock : public HandlerItf {
public:
    MOCK_METHOD(Error, SetUnassignedInstancesStatuses, (const Array<InstanceStatus>&), (override));
};

/**
 * Instance status sender mock.
 */
class SenderMock : public SenderItf {
public:
    MOCK_METHOD(Error, SendInstanceStatus, (const String&, const InstanceStatus&), (override));
    MOCK_METHOD(
        Error, SendNodeInstancesStatuses, (const String&, const String&, const Array<InstanceStatus>&), (override));
};

} // namespace aos::cm::statushandler

#endif
