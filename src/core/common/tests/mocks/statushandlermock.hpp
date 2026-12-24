/*
 * Copyright (C) 2026 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef AOS_CORE_COMMON_TESTS_MOCKS_STATUSHANDLERMOCK_HPP_
#define AOS_CORE_COMMON_TESTS_MOCKS_STATUSHANDLERMOCK_HPP_

#include <gmock/gmock.h>

#include <core/common/statushandler/itf/statushandler.hpp>

namespace aos::statushandler {

/**
 * Instance status listener mock.
 */
class ListenerMock : public ListenerItf {
public:
    MOCK_METHOD(void, OnInstanceStatusChanged, (const InstanceStatus&), (override));
};

/**
 * Instance status provider mock.
 */
class ProviderMock : public ProviderItf {
public:
    MOCK_METHOD(Error, GetAllInstancesStatuses, (Array<InstanceStatus>&), (const, override));
    MOCK_METHOD(Error, SubscribeListener, (ListenerItf&), (override));
    MOCK_METHOD(Error, UnsubscribeListener, (ListenerItf&), (override));
};

/**
 * Instance status handler mock.
 */
class HandlerMock : public HandlerItf {
public:
    MOCK_METHOD(Error, SetNodeInstancesStatuses, (const String&, const Array<InstanceStatus>&), (override));
    MOCK_METHOD(Error, SetInstanceStatus, (const InstanceStatus&), (override));
};

} // namespace aos::statushandler

#endif
