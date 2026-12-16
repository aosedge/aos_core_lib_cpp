/*
 * Copyright (C) 2026 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <memory>
#include <vector>

#include <gmock/gmock.h>

#include <core/cm/statushandler/statushandler.hpp>
#include <core/cm/tests/mocks/nodeinfoprovidermock.hpp>
#include <core/common/tests/stubs/testallocator.hpp>
#include <core/common/tests/utils/log.hpp>
#include <core/common/tests/utils/utils.hpp>

using namespace testing;

namespace aos::cm::statushandler {

namespace {

/***********************************************************************************************************************
 * Consts
 **********************************************************************************************************************/

constexpr auto cNode1 = "node1";
constexpr auto cNode2 = "node2";
constexpr auto cNode3 = "node3";

/***********************************************************************************************************************
 * Mocks
 **********************************************************************************************************************/

class SenderMock : public SenderItf {
public:
    MOCK_METHOD(Error, SendInstanceStatus, (const String& nodeID, const InstanceStatus& status), (override));
    MOCK_METHOD(Error, SendOtherNodesInstancesStatuses, (const String& nodeID, const Array<InstanceStatus>& statuses),
        (override));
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

UnitNodeInfo CreateNodeInfo(const char* nodeID, bool connected)
{
    UnitNodeInfo info;

    info.mNodeID      = nodeID;
    info.mIsConnected = connected;

    return info;
}

std::vector<std::string> GetItemIDs(const Array<InstanceStatus>& statuses)
{
    std::vector<std::string> itemIDs;

    for (const auto& status : statuses) {
        itemIDs.emplace_back(status.mItemID.CStr());
    }

    return itemIDs;
}

} // namespace

/***********************************************************************************************************************
 * Suite
 **********************************************************************************************************************/

class CMStatusHandlerTest : public Test {
protected:
    void SetUp() override
    {
        tests::utils::InitLog();

        EXPECT_CALL(mNodeInfoProvider, SubscribeListener).WillOnce(Invoke([this](auto& listener) {
            mNodeInfoListener = &listener;

            return ErrorEnum::eNone;
        }));

        EXPECT_CALL(mNodeInfoProvider, GetAllNodeIDs).WillOnce(Invoke([](Array<StaticString<cIDLen>>& ids) {
            EXPECT_TRUE(ids.PushBack(cNode1).IsNone());
            EXPECT_TRUE(ids.PushBack(cNode2).IsNone());

            return ErrorEnum::eNone;
        }));

        EXPECT_CALL(mNodeInfoProvider, GetNodeInfo).WillRepeatedly(Invoke([](const String& nodeID, UnitNodeInfo& info) {
            info = CreateNodeInfo(nodeID.CStr(), nodeID == cNode1);

            return ErrorEnum::eNone;
        }));

        ASSERT_TRUE(mStatusHandler.Init(mAllocator, mSender, mNodeInfoProvider).IsNone());
        ASSERT_TRUE(mStatusHandler.Start().IsNone());
        ASSERT_NE(mNodeInfoListener, nullptr);
    }

    void TearDown() override
    {
        EXPECT_CALL(mNodeInfoProvider, UnsubscribeListener).WillOnce(Return(ErrorEnum::eNone));
        EXPECT_TRUE(mStatusHandler.Stop().IsNone());
    }

    void ConnectNode(const char* nodeID)
    {
        EXPECT_CALL(mSender, SendOtherNodesInstancesStatuses(String(nodeID), _)).WillOnce(Return(ErrorEnum::eNone));

        mNodeInfoListener->OnNodeInfoChanged(CreateNodeInfo(nodeID, true));
    }

    tests::TestAllocator                             mAllocator;
    StrictMock<SenderMock>                           mSender;
    NiceMock<nodeinfoprovider::NodeInfoProviderMock> mNodeInfoProvider;
    nodeinfoprovider::NodeInfoListenerItf*           mNodeInfoListener {};
    StatusHandler                                    mStatusHandler;
};

/***********************************************************************************************************************
 * Tests
 **********************************************************************************************************************/

TEST_F(CMStatusHandlerTest, SendInstanceStatusToConnectedNodes)
{
    // Only node1 is connected on start.
    auto status = CreateStatus("item1", cNode3);

    EXPECT_CALL(mSender, SendInstanceStatus(String(cNode1), status)).WillOnce(Return(ErrorEnum::eNone));
    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(status).IsNone());

    ConnectNode(cNode2);

    // Status is not sent to its own node, unchanged status is not sent.
    status = CreateStatus("item2", cNode1);

    EXPECT_CALL(mSender, SendInstanceStatus(String(cNode2), status)).WillOnce(Return(ErrorEnum::eNone));
    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(status).IsNone());
    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(status).IsNone());

    // Status without node is sent to all nodes, send error is not returned.
    status = CreateStatus("item3", "", InstanceStateEnum::eFailed);

    EXPECT_CALL(mSender, SendInstanceStatus(String(cNode1), status)).WillOnce(Return(ErrorEnum::eFailed));
    EXPECT_CALL(mSender, SendInstanceStatus(String(cNode2), status)).WillOnce(Return(ErrorEnum::eNone));
    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(status).IsNone());
}

TEST_F(CMStatusHandlerTest, SendSnapshotToOtherNodesOnNodeStatuses)
{
    ConnectNode(cNode2);

    StaticArray<InstanceStatus, 2> statuses;

    ASSERT_TRUE(statuses.PushBack(CreateStatus("item1", cNode1)).IsNone());
    ASSERT_TRUE(statuses.PushBack(CreateStatus("item2", cNode1)).IsNone());

    std::vector<std::string> sentItemIDs;

    auto saveItemIDs = [&sentItemIDs](const String&, const Array<InstanceStatus>& sent) {
        sentItemIDs = GetItemIDs(sent);

        return ErrorEnum::eNone;
    };

    EXPECT_CALL(mSender, SendOtherNodesInstancesStatuses(String(cNode2), _)).WillOnce(Invoke(saveItemIDs));
    ASSERT_TRUE(mStatusHandler.SetNodeInstancesStatuses(cNode1, statuses).IsNone());

    EXPECT_THAT(sentItemIDs, UnorderedElementsAre("item1", "item2"));

    // Removed instance is not in the next snapshot.
    statuses.PopBack();

    EXPECT_CALL(mSender, SendOtherNodesInstancesStatuses(String(cNode2), _)).WillOnce(Invoke(saveItemIDs));
    ASSERT_TRUE(mStatusHandler.SetNodeInstancesStatuses(cNode1, statuses).IsNone());

    EXPECT_THAT(sentItemIDs, UnorderedElementsAre("item1"));
}

TEST_F(CMStatusHandlerTest, SendOtherNodesInstancesStatusesOnConnect)
{
    EXPECT_CALL(mSender, SendInstanceStatus).WillRepeatedly(Return(ErrorEnum::eNone));

    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(CreateStatus("item1", cNode1)).IsNone());
    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(CreateStatus("failed", "", InstanceStateEnum::eFailed)).IsNone());

    StaticArray<InstanceStatus, 1> node2Statuses;

    ASSERT_TRUE(node2Statuses.PushBack(CreateStatus("item2", cNode2)).IsNone());

    EXPECT_CALL(mSender, SendOtherNodesInstancesStatuses(String(cNode1), _)).WillOnce(Return(ErrorEnum::eNone));
    ASSERT_TRUE(mStatusHandler.SetNodeInstancesStatuses(cNode2, node2Statuses).IsNone());

    std::vector<std::string> sentItemIDs;

    EXPECT_CALL(mSender, SendOtherNodesInstancesStatuses(String(cNode2), _))
        .WillOnce(Invoke([&sentItemIDs](const String&, const Array<InstanceStatus>& statuses) {
            sentItemIDs = GetItemIDs(statuses);

            return ErrorEnum::eNone;
        }));

    mNodeInfoListener->OnNodeInfoChanged(CreateNodeInfo(cNode2, true));

    EXPECT_THAT(sentItemIDs, UnorderedElementsAre("item1", "failed"));

    // Node info change without connection change doesn't send statuses.
    mNodeInfoListener->OnNodeInfoChanged(CreateNodeInfo(cNode2, true));
}

TEST_F(CMStatusHandlerTest, DisconnectedNodeDoesntReceiveStatuses)
{
    mNodeInfoListener->OnNodeInfoChanged(CreateNodeInfo(cNode1, false));

    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(CreateStatus("item1", cNode2)).IsNone());
}

TEST_F(CMStatusHandlerTest, NoMemoryOnConnect)
{
    mAllocator.FailAll();

    mNodeInfoListener->OnNodeInfoChanged(CreateNodeInfo(cNode2, true));

    EXPECT_EQ(mAllocator.NumFailed(), 1);

    mAllocator.Reset();

    // Node is connected even if the snapshot was not sent.
    auto status = CreateStatus("item1", cNode1);

    EXPECT_CALL(mSender, SendInstanceStatus(String(cNode2), status)).WillOnce(Return(ErrorEnum::eNone));
    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(status).IsNone());
}

} // namespace aos::cm::statushandler
