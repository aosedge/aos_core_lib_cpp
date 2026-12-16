/*
 * Copyright (C) 2026 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <memory>

#include <gmock/gmock.h>

#include <core/common/statushandler/statushandler.hpp>
#include <core/common/tests/utils/log.hpp>
#include <core/common/tests/utils/utils.hpp>

using namespace testing;

namespace aos::statushandler {

namespace {

/***********************************************************************************************************************
 * Consts
 **********************************************************************************************************************/

constexpr auto cNode1 = "node1";
constexpr auto cNode2 = "node2";

/***********************************************************************************************************************
 * Mocks
 **********************************************************************************************************************/

class ListenerMock : public ListenerItf {
public:
    MOCK_METHOD(void, OnInstanceStatusChanged, (const InstanceStatus& status), (override));
};

/***********************************************************************************************************************
 * Utils
 **********************************************************************************************************************/

InstanceStatus CreateStatus(
    const char* itemID, uint64_t instance, const char* nodeID, InstanceStateEnum state = InstanceStateEnum::eActive)
{
    InstanceStatus status;

    status.mItemID   = itemID;
    status.mVersion  = "1.0.0";
    status.mInstance = instance;
    status.mNodeID   = nodeID;
    status.mState    = state;

    return status;
}

MATCHER_P(IsInstance, expected, "")
{
    return static_cast<const InstanceIdent&>(arg) == static_cast<const InstanceIdent&>(expected)
        && arg.mNodeID == expected.mNodeID && arg.mState == expected.mState;
}

} // namespace

/***********************************************************************************************************************
 * Suite
 **********************************************************************************************************************/

class StatusHandlerTest : public Test {
protected:
    void SetUp() override
    {
        tests::utils::InitLog();

        ASSERT_TRUE(mStatusHandler.SubscribeListener(mListener).IsNone());
    }

    void TearDown() override { EXPECT_TRUE(mStatusHandler.UnsubscribeListener(mListener).IsNone()); }

    std::vector<InstanceStatus> GetAllStatuses()
    {
        auto statuses = std::make_unique<InstanceStatusArray>();

        EXPECT_TRUE(mStatusHandler.GetAllInstancesStatuses(*statuses).IsNone());

        return std::vector<InstanceStatus>(statuses->begin(), statuses->end());
    }

    std::vector<InstanceStatus> GetNodeStatuses(const char* nodeID)
    {
        auto statuses = std::make_unique<InstanceStatusArray>();

        EXPECT_TRUE(mStatusHandler.GetNodeInstancesStatuses(nodeID, *statuses).IsNone());

        return std::vector<InstanceStatus>(statuses->begin(), statuses->end());
    }

    StrictMock<ListenerMock> mListener;
    StatusHandler            mStatusHandler;
};

/***********************************************************************************************************************
 * Tests
 **********************************************************************************************************************/

TEST_F(StatusHandlerTest, SetInstanceStatusNotifiesOnChangeOnly)
{
    auto status = CreateStatus("item1", 0, cNode1, InstanceStateEnum::eActivating);

    EXPECT_CALL(mListener, OnInstanceStatusChanged(IsInstance(status))).Times(1);
    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(status).IsNone());

    // Same status: no notification.
    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(status).IsNone());

    status.mState = InstanceStateEnum::eActive;

    EXPECT_CALL(mListener, OnInstanceStatusChanged(IsInstance(status))).Times(1);
    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(status).IsNone());

    auto statuses = GetAllStatuses();

    ASSERT_EQ(statuses.size(), 1);
    EXPECT_EQ(statuses[0], status);
}

TEST_F(StatusHandlerTest, GetNodeInstancesStatuses)
{
    EXPECT_CALL(mListener, OnInstanceStatusChanged).Times(3);

    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(CreateStatus("item1", 0, cNode1)).IsNone());
    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(CreateStatus("item1", 1, cNode2)).IsNone());
    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(CreateStatus("item2", 0, cNode1)).IsNone());

    EXPECT_EQ(GetAllStatuses().size(), 3);

    auto node1Statuses = GetNodeStatuses(cNode1);

    ASSERT_EQ(node1Statuses.size(), 2);
    EXPECT_EQ(node1Statuses[0], CreateStatus("item1", 0, cNode1));
    EXPECT_EQ(node1Statuses[1], CreateStatus("item2", 0, cNode1));

    auto node2Statuses = GetNodeStatuses(cNode2);

    ASSERT_EQ(node2Statuses.size(), 1);
    EXPECT_EQ(node2Statuses[0], CreateStatus("item1", 1, cNode2));

    EXPECT_TRUE(GetNodeStatuses("unknown").empty());
}

TEST_F(StatusHandlerTest, SetNodeInstancesStatuses)
{
    EXPECT_CALL(mListener, OnInstanceStatusChanged).Times(3);

    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(CreateStatus("item1", 0, cNode1)).IsNone());
    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(CreateStatus("item2", 0, cNode1)).IsNone());
    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(CreateStatus("item3", 0, cNode2)).IsNone());

    // item1 unchanged, item2 removed, item4 added, item3 of node2 untouched.
    StaticArray<InstanceStatus, 2> node1Statuses;

    ASSERT_TRUE(node1Statuses.PushBack(CreateStatus("item1", 0, cNode1)).IsNone());
    ASSERT_TRUE(node1Statuses.PushBack(CreateStatus("item4", 0, cNode1, InstanceStateEnum::eInactive)).IsNone());

    EXPECT_CALL(mListener, OnInstanceStatusChanged(IsInstance(node1Statuses[1]))).Times(1);
    ASSERT_TRUE(mStatusHandler.SetNodeInstancesStatuses(cNode1, node1Statuses).IsNone());

    auto statuses = GetNodeStatuses(cNode1);

    ASSERT_EQ(statuses.size(), 2);
    EXPECT_EQ(statuses[0], node1Statuses[0]);
    EXPECT_EQ(statuses[1], node1Statuses[1]);

    statuses = GetNodeStatuses(cNode2);

    ASSERT_EQ(statuses.size(), 1);
    EXPECT_EQ(statuses[0], CreateStatus("item3", 0, cNode2));

    // Empty statuses remove all node statuses.
    ASSERT_TRUE(mStatusHandler.SetNodeInstancesStatuses(cNode1, Array<InstanceStatus>()).IsNone());

    EXPECT_TRUE(GetNodeStatuses(cNode1).empty());
    EXPECT_EQ(GetAllStatuses().size(), 1);
}

TEST_F(StatusHandlerTest, SetNodeInstancesStatusesRejectsOtherNodeStatus)
{
    StaticArray<InstanceStatus, 2> statuses;

    ASSERT_TRUE(statuses.PushBack(CreateStatus("item1", 0, cNode1)).IsNone());
    ASSERT_TRUE(statuses.PushBack(CreateStatus("item2", 0, cNode2)).IsNone());

    auto err = mStatusHandler.SetNodeInstancesStatuses(cNode1, statuses);

    EXPECT_TRUE(err.Is(ErrorEnum::eInvalidArgument)) << tests::utils::ErrorToStr(err);
    EXPECT_TRUE(GetAllStatuses().empty());
}

TEST_F(StatusHandlerTest, ClearOrphanStatuses)
{
    EXPECT_CALL(mListener, OnInstanceStatusChanged).Times(3);

    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(CreateStatus("item1", 0, "", InstanceStateEnum::eFailed)).IsNone());
    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(CreateStatus("item2", 0, cNode1)).IsNone());
    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(CreateStatus("item3", 0, "", InstanceStateEnum::eFailed)).IsNone());

    ASSERT_TRUE(mStatusHandler.ClearOrphanStatuses().IsNone());

    auto statuses = GetAllStatuses();

    ASSERT_EQ(statuses.size(), 1);
    EXPECT_EQ(statuses[0], CreateStatus("item2", 0, cNode1));
}

TEST_F(StatusHandlerTest, SubscribeUnsubscribeListener)
{
    StrictMock<ListenerMock> listener;

    ASSERT_TRUE(mStatusHandler.SubscribeListener(listener).IsNone());
    EXPECT_TRUE(mStatusHandler.SubscribeListener(listener).Is(ErrorEnum::eAlreadyExist));

    EXPECT_CALL(mListener, OnInstanceStatusChanged).Times(2);
    EXPECT_CALL(listener, OnInstanceStatusChanged).Times(1);

    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(CreateStatus("item1", 0, cNode1)).IsNone());

    ASSERT_TRUE(mStatusHandler.UnsubscribeListener(listener).IsNone());
    EXPECT_TRUE(mStatusHandler.UnsubscribeListener(listener).Is(ErrorEnum::eNotFound));

    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(CreateStatus("item2", 0, cNode1)).IsNone());
}

TEST_F(StatusHandlerTest, ListenerCanSetStatusFromNotification)
{
    auto dependency = CreateStatus("dependency", 0, cNode1, InstanceStateEnum::eActive);
    auto dependent  = CreateStatus("dependent", 0, cNode1, InstanceStateEnum::eActivating);

    EXPECT_CALL(mListener, OnInstanceStatusChanged(IsInstance(dependency))).WillOnce(Invoke([&](const InstanceStatus&) {
        EXPECT_EQ(GetAllStatuses().size(), 1);
        EXPECT_TRUE(mStatusHandler.SetInstanceStatus(dependent).IsNone());
    }));
    EXPECT_CALL(mListener, OnInstanceStatusChanged(IsInstance(dependent))).Times(1);

    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(dependency).IsNone());

    EXPECT_EQ(GetAllStatuses().size(), 2);
}

} // namespace aos::statushandler
