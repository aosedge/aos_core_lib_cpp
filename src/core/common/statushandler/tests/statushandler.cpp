/*
 * Copyright (C) 2026 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include <gmock/gmock.h>

#include <core/common/tests/mocks/statushandlermock.hpp>
#include <core/common/tests/utils/log.hpp>
#include <core/common/tests/utils/utils.hpp>

#include <core/common/statushandler/statushandler.hpp>

using namespace testing;

namespace aos::statushandler {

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
    status.mInstance  = 0;
    status.mNodeID    = nodeID;
    status.mState     = state;

    return status;
}

MATCHER_P3(StatusEq, itemID, nodeID, state, "")
{
    return arg.mItemID == itemID && arg.mNodeID == nodeID && arg.mState == state;
}

std::unique_ptr<InstanceStatusArray> CreateStatuses(std::initializer_list<const char*> itemIDs, const char* nodeID,
    InstanceStateEnum state = InstanceStateEnum::eActive)
{
    auto statuses = std::make_unique<InstanceStatusArray>();

    for (const auto* itemID : itemIDs) {
        EXPECT_TRUE(statuses->PushBack(CreateStatus(itemID, nodeID, state)).IsNone());
    }

    return statuses;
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

        mStatusHandler = std::make_unique<StatusHandler>();

        ASSERT_TRUE(mStatusHandler->SubscribeListener(mListener).IsNone());
    }

    void TearDown() override { EXPECT_TRUE(mStatusHandler->UnsubscribeListener(mListener).IsNone()); }

    std::vector<InstanceStatus> GetAll()
    {
        auto statuses = std::make_unique<InstanceStatusArray>();

        EXPECT_TRUE(mStatusHandler->GetAllInstancesStatuses(*statuses).IsNone());

        return std::vector<InstanceStatus>(statuses->begin(), statuses->end());
    }

    void SetNodeStatuses(const char* nodeID, std::initializer_list<const char*> itemIDs,
        InstanceStateEnum state = InstanceStateEnum::eActive)
    {
        ASSERT_TRUE(mStatusHandler->SetNodeInstancesStatuses(nodeID, *CreateStatuses(itemIDs, nodeID, state)).IsNone());
    }

    StrictMock<ListenerMock>       mListener;
    std::unique_ptr<StatusHandler> mStatusHandler;
};

/***********************************************************************************************************************
 * Tests
 **********************************************************************************************************************/

TEST_F(StatusHandlerTest, SubscribeUnsubscribeErrors)
{
    EXPECT_TRUE(mStatusHandler->SubscribeListener(mListener).Is(ErrorEnum::eAlreadyExist));

    ListenerMock other;

    EXPECT_TRUE(mStatusHandler->UnsubscribeListener(other).Is(ErrorEnum::eNotFound));
}

TEST_F(StatusHandlerTest, SetNodeInstancesStatusesReplacesNodeList)
{
    EXPECT_CALL(mListener, OnInstanceStatusChanged(StatusEq("item1", "node1", InstanceStateEnum::eActive)));
    EXPECT_CALL(mListener, OnInstanceStatusChanged(StatusEq("item2", "node1", InstanceStateEnum::eActive)));
    EXPECT_CALL(mListener, OnInstanceStatusChanged(StatusEq("item3", "node2", InstanceStateEnum::eActive)));

    SetNodeStatuses("node1", {"item1", "item2"});
    SetNodeStatuses("node2", {"item3"});

    // Not changed list doesn't notify listeners.
    SetNodeStatuses("node1", {"item1", "item2"});

    Mock::VerifyAndClearExpectations(&mListener);

    // Removed instance is not notified.
    EXPECT_CALL(mListener, OnInstanceStatusChanged(StatusEq("item2", "node1", InstanceStateEnum::eFailed)));
    EXPECT_CALL(mListener, OnInstanceStatusChanged(StatusEq("item4", "node1", InstanceStateEnum::eFailed)));

    SetNodeStatuses("node1", {"item2", "item4"}, InstanceStateEnum::eFailed);

    EXPECT_THAT(GetAll(),
        UnorderedElementsAre(StatusEq("item2", "node1", InstanceStateEnum::eFailed),
            StatusEq("item4", "node1", InstanceStateEnum::eFailed),
            StatusEq("item3", "node2", InstanceStateEnum::eActive)));

    SetNodeStatuses("node1", {});

    EXPECT_THAT(GetAll(), ElementsAre(StatusEq("item3", "node2", InstanceStateEnum::eActive)));
}

TEST_F(StatusHandlerTest, SetInstanceStatusUpdatesKnownInstanceOnly)
{
    EXPECT_CALL(mListener, OnInstanceStatusChanged(StatusEq("item1", "node1", InstanceStateEnum::eInactive)));

    SetNodeStatuses("node1", {"item1"}, InstanceStateEnum::eInactive);

    Mock::VerifyAndClearExpectations(&mListener);

    // Instance is not in the node list.
    ASSERT_TRUE(mStatusHandler->SetInstanceStatus(CreateStatus("item2", "node1")).IsNone());
    // Instance is in the list of another node.
    ASSERT_TRUE(mStatusHandler->SetInstanceStatus(CreateStatus("item1", "node2")).IsNone());

    EXPECT_THAT(GetAll(), ElementsAre(StatusEq("item1", "node1", InstanceStateEnum::eInactive)));

    EXPECT_CALL(mListener, OnInstanceStatusChanged(StatusEq("item1", "node1", InstanceStateEnum::eActive)));

    ASSERT_TRUE(mStatusHandler->SetInstanceStatus(CreateStatus("item1", "node1")).IsNone());
    ASSERT_TRUE(mStatusHandler->SetInstanceStatus(CreateStatus("item1", "node1")).IsNone());

    Mock::VerifyAndClearExpectations(&mListener);

    // Error details are compared too.
    auto status = CreateStatus("item1", "node1", InstanceStateEnum::eFailed);

    status.mError = Error(ErrorEnum::eFailed, 1, "exit code 1");

    EXPECT_CALL(mListener, OnInstanceStatusChanged(StatusEq("item1", "node1", InstanceStateEnum::eFailed))).Times(2);

    ASSERT_TRUE(mStatusHandler->SetInstanceStatus(status).IsNone());

    status.mError = Error(ErrorEnum::eFailed, 2, "exit code 2");

    ASSERT_TRUE(mStatusHandler->SetInstanceStatus(status).IsNone());
}

TEST_F(StatusHandlerTest, NodeIDMismatchIsRejected)
{
    auto statuses = CreateStatuses({"item1"}, "node2");

    EXPECT_TRUE(mStatusHandler->SetNodeInstancesStatuses("node1", *statuses).Is(ErrorEnum::eInvalidArgument));
    EXPECT_TRUE(mStatusHandler->SetNodeInstancesStatuses("", *statuses).Is(ErrorEnum::eInvalidArgument));

    EXPECT_TRUE(GetAll().empty());
}

TEST_F(StatusHandlerTest, ListThatDoesNotFitIsRejected)
{
    auto statuses = std::make_unique<InstanceStatusArray>();

    auto setStatuses = [&](const char* nodeID, size_t count, InstanceStateEnum state) {
        statuses->Clear();

        for (size_t i = 0; i < count; i++) {
            EXPECT_TRUE(statuses->PushBack(CreateStatus(("item" + std::to_string(i)).c_str(), nodeID, state)).IsNone());
        }

        return mStatusHandler->SetNodeInstancesStatuses(nodeID, *statuses);
    };

    EXPECT_CALL(mListener, OnInstanceStatusChanged(_)).Times(AnyNumber());

    // Fill the storage: node1 list is one item shorter, the unassigned list takes the last item.
    ASSERT_TRUE(setStatuses("node1", cMaxNumInstances - 1, InstanceStateEnum::eActive).IsNone());
    ASSERT_TRUE(setStatuses("node2", cMaxNumInstances, InstanceStateEnum::eActive).IsNone());
    ASSERT_TRUE(setStatuses("", 1, InstanceStateEnum::eActive).IsNone());

    // Replacing a list of the same size fits.
    ASSERT_TRUE(setStatuses("node2", cMaxNumInstances, InstanceStateEnum::eActive).IsNone());

    Mock::VerifyAndClearExpectations(&mListener);

    EXPECT_TRUE(setStatuses("node3", 1, InstanceStateEnum::eActive).Is(ErrorEnum::eNoMemory));

    // Node list is not updated partially.
    EXPECT_TRUE(setStatuses("node1", cMaxNumInstances, InstanceStateEnum::eFailed).Is(ErrorEnum::eNoMemory));

    auto all = GetAll();

    ASSERT_EQ(all.size(), cMaxNumInstances);
    EXPECT_THAT(all, Each(Field(&InstanceStatus::mState, InstanceStateEnum::eActive)));
}

TEST_F(StatusHandlerTest, NodeStatusWinsOverUnassignedStatus)
{
    EXPECT_CALL(mListener, OnInstanceStatusChanged(StatusEq("item1", "", InstanceStateEnum::eFailed)));
    EXPECT_CALL(mListener, OnInstanceStatusChanged(StatusEq("item1", "node1", InstanceStateEnum::eInactive)));

    SetNodeStatuses("", {"item1"}, InstanceStateEnum::eFailed);
    SetNodeStatuses("node1", {"item1"}, InstanceStateEnum::eInactive);

    EXPECT_THAT(GetAll(), ElementsAre(StatusEq("item1", "node1", InstanceStateEnum::eInactive)));

    Mock::VerifyAndClearExpectations(&mListener);

    // Not visible status doesn't notify.
    SetNodeStatuses("", {"item1"}, InstanceStateEnum::eActive);

    EXPECT_CALL(mListener, OnInstanceStatusChanged(StatusEq("item1", "", InstanceStateEnum::eActive)));

    SetNodeStatuses("node1", {});

    EXPECT_THAT(GetAll(), ElementsAre(StatusEq("item1", "", InstanceStateEnum::eActive)));
}

TEST_F(StatusHandlerTest, ActiveStatusWinsOverOtherStates)
{
    EXPECT_CALL(mListener, OnInstanceStatusChanged(StatusEq("item1", "node1", InstanceStateEnum::eInactive)));
    EXPECT_CALL(mListener, OnInstanceStatusChanged(StatusEq("item1", "node2", InstanceStateEnum::eActive)));

    SetNodeStatuses("node1", {"item1"}, InstanceStateEnum::eInactive);
    SetNodeStatuses("node2", {"item1"}, InstanceStateEnum::eActive);

    Mock::VerifyAndClearExpectations(&mListener);

    // Both are active: the visible status is kept.
    ASSERT_TRUE(mStatusHandler->SetInstanceStatus(CreateStatus("item1", "node1")).IsNone());

    EXPECT_THAT(GetAll(), ElementsAre(StatusEq("item1", "node2", InstanceStateEnum::eActive)));

    // Visible status is not active anymore.
    EXPECT_CALL(mListener, OnInstanceStatusChanged(StatusEq("item1", "node1", InstanceStateEnum::eActive)));

    ASSERT_TRUE(mStatusHandler->SetInstanceStatus(CreateStatus("item1", "node2", InstanceStateEnum::eFailed)).IsNone());

    EXPECT_THAT(GetAll(), ElementsAre(StatusEq("item1", "node1", InstanceStateEnum::eActive)));
}

TEST_F(StatusHandlerTest, StatusOfMovedInstanceBecomesVisible)
{
    EXPECT_CALL(mListener, OnInstanceStatusChanged(StatusEq("item1", "node1", InstanceStateEnum::eActive)));

    SetNodeStatuses("node1", {"item1"});

    Mock::VerifyAndClearExpectations(&mListener);

    SetNodeStatuses("node2", {"item1"}, InstanceStateEnum::eInactive);

    ASSERT_TRUE(
        mStatusHandler->SetInstanceStatus(CreateStatus("item1", "node2", InstanceStateEnum::eWaiting)).IsNone());

    EXPECT_THAT(GetAll(), ElementsAre(StatusEq("item1", "node1", InstanceStateEnum::eActive)));

    EXPECT_CALL(mListener, OnInstanceStatusChanged(StatusEq("item1", "node2", InstanceStateEnum::eWaiting)));

    SetNodeStatuses("node1", {});

    EXPECT_THAT(GetAll(), ElementsAre(StatusEq("item1", "node2", InstanceStateEnum::eWaiting)));
}

TEST_F(StatusHandlerTest, ListenerCanGetStatuses)
{
    EXPECT_CALL(mListener, OnInstanceStatusChanged(_)).WillOnce(Invoke([this](const InstanceStatus&) {
        EXPECT_THAT(GetAll(), ElementsAre(StatusEq("item1", "node1", InstanceStateEnum::eActive)));
    }));

    SetNodeStatuses("node1", {"item1"});
}

} // namespace aos::statushandler
