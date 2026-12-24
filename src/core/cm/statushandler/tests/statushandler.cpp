/*
 * Copyright (C) 2026 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <memory>
#include <string>
#include <vector>

#include <gmock/gmock.h>

#include <core/common/tests/utils/log.hpp>
#include <core/common/tests/utils/utils.hpp>
#include <core/common/tools/heapallocator.hpp>

#include <core/cm/tests/mocks/nodeinfoprovidermock.hpp>
#include <core/cm/tests/mocks/statushandlermock.hpp>

#include <core/cm/statushandler/statushandler.hpp>

using namespace testing;

namespace aos::cm::statushandler {

namespace {

/***********************************************************************************************************************
 * Static
 **********************************************************************************************************************/

InstanceStatus CreateStatus(
    const char* itemID, const char* nodeID, InstanceStateEnum state = InstanceStateEnum::eActive)
{
    InstanceStatus status;

    status.mItemID    = itemID;
    status.mSubjectID = "subject";
    status.mNodeID    = nodeID;
    status.mState     = state;

    return status;
}

std::unique_ptr<UnitNodeInfo> CreateNodeInfo(
    const char* nodeID, bool isConnected, bool hasSM = true, NodeStateEnum state = NodeStateEnum::eProvisioned)
{
    auto info = std::make_unique<UnitNodeInfo>();

    info->mNodeID      = nodeID;
    info->mIsConnected = isConnected;
    info->mState       = state;

    if (hasSM) {
        info->mAttrs.PushBack({cAttrAosComponents, "iam,sm"});
    }

    return info;
}

MATCHER_P(StatusesAre, itemIDs, "")
{
    std::vector<std::string> ids;

    for (const auto& status : arg) {
        ids.emplace_back(status.mItemID.CStr());
    }

    return ExplainMatchResult(UnorderedElementsAreArray(itemIDs), ids, result_listener);
}

} // namespace

/***********************************************************************************************************************
 * Suite
 **********************************************************************************************************************/

class CMStatusHandlerTest : public Test {
protected:
    using ItemIDs = std::vector<std::string>;

    void SetUp() override
    {
        tests::utils::InitLog();

        ON_CALL(mNodeInfoProvider, SubscribeListener).WillByDefault(Invoke([this](auto& listener) {
            mNodeInfoListener = &listener;

            return ErrorEnum::eNone;
        }));

        ON_CALL(mNodeInfoProvider, UnsubscribeListener).WillByDefault(Return(ErrorEnum::eNone));
        ON_CALL(mSender, SendInstanceStatus).WillByDefault(Return(ErrorEnum::eNone));
        ON_CALL(mSender, SendNodeInstancesStatuses).WillByDefault(Return(ErrorEnum::eNone));

        ASSERT_TRUE(mStatusHandler.Init(mAllocator, mNodeInfoProvider, mSender).IsNone());
        ASSERT_TRUE(mStatusHandler.Start().IsNone());
        ASSERT_NE(mNodeInfoListener, nullptr);
    }

    void TearDown() override { EXPECT_TRUE(mStatusHandler.Stop().IsNone()); }

    // Activates node1 and node2 with empty storage: each of them gets the empty list of unassigned instances.
    void ActivateNodes()
    {
        ExpectSendNodeStatuses("node1", "", {});
        ExpectSendNodeStatuses("node2", "", {});

        ChangeNodeInfo("node1", true);
        ChangeNodeInfo("node2", true);

        Mock::VerifyAndClearExpectations(&mSender);
    }

    void ChangeNodeInfo(
        const char* nodeID, bool isConnected, bool hasSM = true, NodeStateEnum state = NodeStateEnum::eProvisioned)
    {
        mNodeInfoListener->OnNodeInfoChanged(*CreateNodeInfo(nodeID, isConnected, hasSM, state));
    }

    void SetNodeStatuses(const char* nodeID, const ItemIDs& itemIDs)
    {
        auto statuses = std::make_unique<InstanceStatusArray>();

        for (const auto& itemID : itemIDs) {
            ASSERT_TRUE(statuses->PushBack(CreateStatus(itemID.c_str(), nodeID)).IsNone());
        }

        if (*nodeID == '\0') {
            ASSERT_TRUE(mStatusHandler.SetUnassignedInstancesStatuses(*statuses).IsNone());
        } else {
            ASSERT_TRUE(mStatusHandler.SetNodeInstancesStatuses(nodeID, *statuses).IsNone());
        }
    }

    void ExpectSendNodeStatuses(const char* targetNodeID, const char* nodeID, const ItemIDs& itemIDs)
    {
        EXPECT_CALL(mSender, SendNodeInstancesStatuses(String(targetNodeID), String(nodeID), StatusesAre(itemIDs)));
    }

    std::vector<InstanceStatus> GetAll()
    {
        auto statuses = std::make_unique<InstanceStatusArray>();

        EXPECT_TRUE(mStatusHandler.GetAllInstancesStatuses(*statuses).IsNone());

        return std::vector<InstanceStatus>(statuses->begin(), statuses->end());
    }

    HeapAllocator                                    mAllocator;
    NiceMock<nodeinfoprovider::NodeInfoProviderMock> mNodeInfoProvider;
    StrictMock<SenderMock>                           mSender;
    nodeinfoprovider::NodeInfoListenerItf*           mNodeInfoListener {};
    StatusHandler                                    mStatusHandler;
};

/***********************************************************************************************************************
 * Tests
 **********************************************************************************************************************/

TEST_F(CMStatusHandlerTest, ActivatedNodeGetsAllLists)
{
    // No active nodes: nothing is sent.
    SetNodeStatuses("node1", {"item1", "item2"});
    SetNodeStatuses("", {"item3"});

    // Node gets the lists of other nodes and of unassigned instances.
    ExpectSendNodeStatuses("node1", "", {"item3"});

    ChangeNodeInfo("node1", true);

    Mock::VerifyAndClearExpectations(&mSender);

    // Node sends its list before it becomes active.
    ExpectSendNodeStatuses("node1", "node2", {"item4"});

    SetNodeStatuses("node2", {"item4"});

    Mock::VerifyAndClearExpectations(&mSender);

    ExpectSendNodeStatuses("node2", "node1", {"item1", "item2"});
    ExpectSendNodeStatuses("node2", "", {"item3"});

    ChangeNodeInfo("node2", true);

    Mock::VerifyAndClearExpectations(&mSender);

    // Node info change of an active node sends nothing.
    ChangeNodeInfo("node2", true);
}

TEST_F(CMStatusHandlerTest, NodeWithoutSMIsNotActivated)
{
    ChangeNodeInfo("node1", true, false);
    ChangeNodeInfo("node2", true, true, NodeStateEnum::eUnprovisioned);
    ChangeNodeInfo("node3", false);
}

TEST_F(CMStatusHandlerTest, SetNodeInstancesStatusesSendsListToOtherActiveNodes)
{
    ActivateNodes();

    ExpectSendNodeStatuses("node2", "node1", {"item1"});

    SetNodeStatuses("node1", {"item1"});

    Mock::VerifyAndClearExpectations(&mSender);

    // The list is sent even if it is not changed.
    ExpectSendNodeStatuses("node2", "node1", {"item1"});

    SetNodeStatuses("node1", {"item1"});

    Mock::VerifyAndClearExpectations(&mSender);

    ExpectSendNodeStatuses("node1", "node3", {});
    ExpectSendNodeStatuses("node2", "node3", {});

    SetNodeStatuses("node3", {});

    Mock::VerifyAndClearExpectations(&mSender);

    // Invalid list is neither stored nor sent.
    auto statuses = std::make_unique<InstanceStatusArray>();

    ASSERT_TRUE(statuses->PushBack(CreateStatus("item2", "node2")).IsNone());

    EXPECT_TRUE(mStatusHandler.SetNodeInstancesStatuses("node1", *statuses).Is(ErrorEnum::eInvalidArgument));
    EXPECT_TRUE(mStatusHandler.SetUnassignedInstancesStatuses(*statuses).Is(ErrorEnum::eInvalidArgument));
}

TEST_F(CMStatusHandlerTest, SetUnassignedInstancesStatusesSendsListToAllActiveNodes)
{
    ActivateNodes();

    ExpectSendNodeStatuses("node1", "", {"item1"});
    ExpectSendNodeStatuses("node2", "", {"item1"});

    SetNodeStatuses("", {"item1"});

    Mock::VerifyAndClearExpectations(&mSender);

    ExpectSendNodeStatuses("node1", "", {});
    ExpectSendNodeStatuses("node2", "", {});

    SetNodeStatuses("", {});

    EXPECT_TRUE(GetAll().empty());
}

TEST_F(CMStatusHandlerTest, SetInstanceStatusSendsChangeToOtherActiveNodes)
{
    ActivateNodes();

    EXPECT_CALL(mSender, SendNodeInstancesStatuses).Times(AnyNumber());

    SetNodeStatuses("node1", {"item1"});
    SetNodeStatuses("", {"item2"});

    Mock::VerifyAndClearExpectations(&mSender);

    auto status = CreateStatus("item1", "node1", InstanceStateEnum::eFailed);

    EXPECT_CALL(mSender, SendInstanceStatus(String("node2"), status));

    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(status).IsNone());

    // Not changed status is not sent.
    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(status).IsNone());

    // Status of unknown instance is ignored.
    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(CreateStatus("item3", "node1")).IsNone());

    Mock::VerifyAndClearExpectations(&mSender);

    status = CreateStatus("item2", "", InstanceStateEnum::eFailed);

    EXPECT_CALL(mSender, SendInstanceStatus(String("node1"), status));
    EXPECT_CALL(mSender, SendInstanceStatus(String("node2"), status));

    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(status).IsNone());
}

TEST_F(CMStatusHandlerTest, DeactivatedNodeStatusesAreRemoved)
{
    ActivateNodes();

    EXPECT_CALL(mSender, SendNodeInstancesStatuses).Times(AnyNumber());

    SetNodeStatuses("node1", {"item1"});
    SetNodeStatuses("node3", {"item3"});

    Mock::VerifyAndClearExpectations(&mSender);

    // Statuses of inactive node are kept.
    ChangeNodeInfo("node3", false);

    EXPECT_EQ(GetAll().size(), 2);

    ExpectSendNodeStatuses("node2", "node1", {});

    ChangeNodeInfo("node1", false);

    Mock::VerifyAndClearExpectations(&mSender);

    EXPECT_THAT(GetAll(), ElementsAre(Field(&InstanceStatus::mNodeID, String("node3"))));

    // Statuses are not sent to inactive node.
    ExpectSendNodeStatuses("node2", "node3", {});

    SetNodeStatuses("node3", {});

    Mock::VerifyAndClearExpectations(&mSender);

    // Unprovisioned node becomes inactive.
    ExpectSendNodeStatuses("node1", "", {});

    ChangeNodeInfo("node1", true);

    Mock::VerifyAndClearExpectations(&mSender);

    ExpectSendNodeStatuses("node2", "node1", {});

    ChangeNodeInfo("node1", true, true, NodeStateEnum::eUnprovisioned);
}

TEST_F(CMStatusHandlerTest, ReactivatedNodeGetsAllListsAgain)
{
    ActivateNodes();

    EXPECT_CALL(mSender, SendNodeInstancesStatuses).Times(AnyNumber());

    SetNodeStatuses("node2", {"item2"});
    SetNodeStatuses("", {"item3"});

    ChangeNodeInfo("node1", false);

    Mock::VerifyAndClearExpectations(&mSender);

    ExpectSendNodeStatuses("node1", "node2", {"item2"});
    ExpectSendNodeStatuses("node1", "", {"item3"});

    ChangeNodeInfo("node1", true);
}

TEST_F(CMStatusHandlerTest, StatusesAreNotSentAfterStop)
{
    ActivateNodes();

    ASSERT_TRUE(mStatusHandler.Stop().IsNone());

    SetNodeStatuses("node1", {"item1"});
    SetNodeStatuses("", {"item2"});

    EXPECT_EQ(GetAll().size(), 2);
}

} // namespace aos::cm::statushandler
