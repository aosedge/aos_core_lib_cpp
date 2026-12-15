/*
 * Copyright (C) 2026 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <memory>

#include <gmock/gmock.h>

#include <core/common/tests/utils/log.hpp>
#include <core/common/tests/utils/utils.hpp>
#include <core/common/tools/heapallocator.hpp>
#include <core/sm/statushandler/statushandler.hpp>

using namespace testing;

namespace aos::sm::statushandler {

namespace {

/***********************************************************************************************************************
 * Consts
 **********************************************************************************************************************/

constexpr auto cLocalNode = "local";
constexpr auto cNode1     = "node1";
constexpr auto cNode2     = "node2";

/***********************************************************************************************************************
 * Mocks
 **********************************************************************************************************************/

class SenderMock : public SenderItf {
public:
    MOCK_METHOD(Error, SendInstanceStatus, (const InstanceStatus& status), (override));
    MOCK_METHOD(Error, SendNodeInstancesStatuses, (const Array<InstanceStatus>& statuses), (override));
};

class ListenerMock : public aos::statushandler::ListenerItf {
public:
    MOCK_METHOD(void, OnInstanceStatusChanged, (const InstanceStatus& status), (override));
};

/***********************************************************************************************************************
 * Utils
 **********************************************************************************************************************/

InstanceStatus CreateStatus(
    const char* itemID, const char* nodeID, InstanceStateEnum state = InstanceStateEnum::eActive)
{
    InstanceStatus status;

    status.mItemID  = itemID;
    status.mVersion = "1.0.0";
    status.mNodeID  = nodeID;
    status.mState   = state;

    return status;
}

} // namespace

/***********************************************************************************************************************
 * Suite
 **********************************************************************************************************************/

class SMStatusHandlerTest : public Test {
protected:
    void SetUp() override
    {
        tests::utils::InitLog();

        ASSERT_TRUE(mStatusHandler.Init(mAllocator, cLocalNode, mSender).IsNone());
        ASSERT_TRUE(mStatusHandler.SubscribeListener(mListener).IsNone());
    }

    std::vector<InstanceStatus> GetNodeStatuses(const char* nodeID)
    {
        auto statuses = std::make_unique<InstanceStatusArray>();

        EXPECT_TRUE(mStatusHandler.GetNodeInstancesStatuses(nodeID, *statuses).IsNone());

        return std::vector<InstanceStatus>(statuses->begin(), statuses->end());
    }

    size_t GetStatusesCount()
    {
        auto statuses = std::make_unique<InstanceStatusArray>();

        EXPECT_TRUE(mStatusHandler.GetAllInstancesStatuses(*statuses).IsNone());

        return statuses->Size();
    }

    HeapAllocator          mAllocator;
    StrictMock<SenderMock> mSender;
    NiceMock<ListenerMock> mListener;
    StatusHandler          mStatusHandler;
};

/***********************************************************************************************************************
 * Tests
 **********************************************************************************************************************/

TEST_F(SMStatusHandlerTest, SendChangedLocalInstanceStatus)
{
    auto status = CreateStatus("item1", cLocalNode, InstanceStateEnum::eActivating);

    EXPECT_CALL(mSender, SendInstanceStatus(status)).WillOnce(Return(ErrorEnum::eNone));
    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(status).IsNone());

    // Unchanged status is not sent.
    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(status).IsNone());

    status.mState = InstanceStateEnum::eActive;

    EXPECT_CALL(mSender, SendInstanceStatus(status)).WillOnce(Return(ErrorEnum::eNone));
    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(status).IsNone());
}

TEST_F(SMStatusHandlerTest, StatusWithoutNodeIsLocal)
{
    auto status      = CreateStatus("item1", "");
    auto localStatus = CreateStatus("item1", cLocalNode);

    EXPECT_CALL(mSender, SendInstanceStatus(localStatus)).WillOnce(Return(ErrorEnum::eNone));
    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(status).IsNone());

    StaticArray<InstanceStatus, 2> statuses;
    StaticArray<InstanceStatus, 2> localStatuses;

    ASSERT_TRUE(statuses.PushBack(status).IsNone());
    ASSERT_TRUE(statuses.PushBack(CreateStatus("item2", "")).IsNone());
    ASSERT_TRUE(localStatuses.PushBack(localStatus).IsNone());
    ASSERT_TRUE(localStatuses.PushBack(CreateStatus("item2", cLocalNode)).IsNone());

    EXPECT_CALL(mSender, SendNodeInstancesStatuses(Array<InstanceStatus>(localStatuses)))
        .WillOnce(Return(ErrorEnum::eNone));
    ASSERT_TRUE(mStatusHandler.SetNodeInstancesStatuses("", statuses).IsNone());

    auto stored = GetNodeStatuses(cLocalNode);

    ASSERT_EQ(stored.size(), 2);
    EXPECT_EQ(stored[0], localStatuses[0]);
    EXPECT_EQ(stored[1], localStatuses[1]);
}

TEST_F(SMStatusHandlerTest, DontSendOtherNodeInstanceStatus)
{
    auto status = CreateStatus("item1", cNode1);

    EXPECT_CALL(mListener, OnInstanceStatusChanged(status)).Times(1);
    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(status).IsNone());

    EXPECT_EQ(GetNodeStatuses(cNode1).size(), 1);
}

TEST_F(SMStatusHandlerTest, SetOtherNodeInstanceStatus)
{
    // Status without node from CM is not a local status and is not sent back.
    auto orphanStatus = CreateStatus("failed", "", InstanceStateEnum::eFailed);

    EXPECT_CALL(mListener, OnInstanceStatusChanged(orphanStatus)).Times(1);
    ASSERT_TRUE(mStatusHandler.SetOtherNodeInstanceStatus(orphanStatus).IsNone());

    EXPECT_TRUE(GetNodeStatuses(cLocalNode).empty());
    EXPECT_EQ(GetNodeStatuses("").size(), 1);

    auto otherStatus = CreateStatus("item1", cNode1);

    EXPECT_CALL(mListener, OnInstanceStatusChanged(otherStatus)).Times(1);
    ASSERT_TRUE(mStatusHandler.SetOtherNodeInstanceStatus(otherStatus).IsNone());

    auto err = mStatusHandler.SetOtherNodeInstanceStatus(CreateStatus("item2", cLocalNode));

    EXPECT_TRUE(err.Is(ErrorEnum::eInvalidArgument)) << tests::utils::ErrorToStr(err);
}

TEST_F(SMStatusHandlerTest, SendErrorIsNotReturned)
{
    auto status = CreateStatus("item1", cLocalNode);

    EXPECT_CALL(mSender, SendInstanceStatus(status)).WillOnce(Return(ErrorEnum::eFailed));
    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(status).IsNone());

    EXPECT_EQ(GetNodeStatuses(cLocalNode).size(), 1);
}

TEST_F(SMStatusHandlerTest, SetNodeInstancesStatuses)
{
    StaticArray<InstanceStatus, 2> statuses;

    ASSERT_TRUE(statuses.PushBack(CreateStatus("item1", cLocalNode)).IsNone());
    ASSERT_TRUE(statuses.PushBack(CreateStatus("item2", cLocalNode)).IsNone());

    EXPECT_CALL(mSender, SendNodeInstancesStatuses(Array<InstanceStatus>(statuses))).WillOnce(Return(ErrorEnum::eNone));
    ASSERT_TRUE(mStatusHandler.SetNodeInstancesStatuses(cLocalNode, statuses).IsNone());

    EXPECT_EQ(GetNodeStatuses(cLocalNode).size(), 2);

    auto err = mStatusHandler.SetNodeInstancesStatuses(cNode1, Array<InstanceStatus>());

    EXPECT_TRUE(err.Is(ErrorEnum::eInvalidArgument)) << tests::utils::ErrorToStr(err);
    EXPECT_EQ(GetNodeStatuses(cLocalNode).size(), 2);
}

TEST_F(SMStatusHandlerTest, SetOtherNodesInstancesStatuses)
{
    EXPECT_CALL(mSender, SendInstanceStatus).WillOnce(Return(ErrorEnum::eNone));
    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(CreateStatus("local1", cLocalNode)).IsNone());

    StaticArray<InstanceStatus, 3> statuses;

    ASSERT_TRUE(statuses.PushBack(CreateStatus("item1", cNode1)).IsNone());
    ASSERT_TRUE(statuses.PushBack(CreateStatus("item2", cNode2)).IsNone());
    ASSERT_TRUE(statuses.PushBack(CreateStatus("failed", "", InstanceStateEnum::eFailed)).IsNone());

    ASSERT_TRUE(mStatusHandler.SetOtherNodesInstancesStatuses(statuses).IsNone());

    EXPECT_EQ(GetStatusesCount(), 4);

    // New snapshot replaces all other nodes statuses and keeps local ones.
    statuses.Clear();

    ASSERT_TRUE(statuses.PushBack(CreateStatus("item3", cNode2)).IsNone());

    ASSERT_TRUE(mStatusHandler.SetOtherNodesInstancesStatuses(statuses).IsNone());

    EXPECT_EQ(GetStatusesCount(), 2);
    EXPECT_EQ(GetNodeStatuses(cLocalNode).size(), 1);
    EXPECT_TRUE(GetNodeStatuses(cNode1).empty());
    EXPECT_EQ(GetNodeStatuses(cNode2).size(), 1);

    // Local node status is not accepted in other nodes snapshot.
    ASSERT_TRUE(statuses.PushBack(CreateStatus("local2", cLocalNode)).IsNone());

    auto err = mStatusHandler.SetOtherNodesInstancesStatuses(statuses);

    EXPECT_TRUE(err.Is(ErrorEnum::eInvalidArgument)) << tests::utils::ErrorToStr(err);
}

} // namespace aos::sm::statushandler
