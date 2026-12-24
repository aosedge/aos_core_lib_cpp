/*
 * Copyright (C) 2026 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef AOS_CORE_SM_TESTS_MOCKS_STATUSHANDLERMOCK_HPP_
#define AOS_CORE_SM_TESTS_MOCKS_STATUSHANDLERMOCK_HPP_

#include <gmock/gmock.h>

#include <core/sm/statushandler/itf/sender.hpp>

namespace aos::sm::statushandler {

/**
 * Instance status sender mock.
 */
class SenderMock : public SenderItf {
public:
    MOCK_METHOD(Error, SendInstanceStatus, (const InstanceStatus&), (override));
    MOCK_METHOD(Error, SendNodeInstancesStatuses, (const Array<InstanceStatus>&), (override));
};

} // namespace aos::sm::statushandler

#endif
