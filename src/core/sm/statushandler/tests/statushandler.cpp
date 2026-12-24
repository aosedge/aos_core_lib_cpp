/*
 * Copyright (C) 2026 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <memory>
#include <string>
#include <vector>

#include <gmock/gmock.h>

#include <core/common/tests/mocks/currentnodeinfoprovidermock.hpp>
#include <core/common/tests/mocks/statushandlermock.hpp>
#include <core/common/tests/utils/log.hpp>
#include <core/common/tests/utils/utils.hpp>
#include <core/common/tools/heapallocator.hpp>

#include <core/sm/tests/mocks/statushandlermock.hpp>

#include <core/sm/statushandler/statushandler.hpp>

using namespace testing;

namespace aos::sm::statushandler {

namespace {

/***********************************************************************************************************************
 * Consts
 **********************************************************************************************************************/

constexpr auto cNodeID = "node1";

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

MATCHER_P2(StatusEq, itemID, nodeID, "")
{
    return arg.mItemID == itemID && arg.mNodeID == nodeID;
}

MATCHER_P(StatusesAre, itemIDs, "")
{
    std::vector<std::string> ids;

    for (const auto& status : arg) {
        ids.emplace_back(status.mItemID.CStr());
    }

    return ExplainMatchResult(UnorderedElementsAreArray(itemIDs), ids, result_listener);
}

/***********************************************************************************************************************
 * Mocks
 **********************************************************************************************************************/

class ConnectionMock : public smclient::ConnectionItf {
public:
    MOCK_METHOD(Error, SubscribeListener, (smclient::ConnectListenerItf&), (override));
    MOCK_METHOD(Error, UnsubscribeListener, (smclient::ConnectListenerItf&), (override));
};

} // namespace

/***********************************************************************************************************************
 * Suite
 **********************************************************************************************************************/

class SMStatusHandlerTest : public Test {
protected:
    void SetUp() override
    {
        tests::utils::InitLog();

        EXPECT_CALL(mCurrentNodeInfoProvider, GetCurrentNodeInfo).WillOnce(Invoke([](NodeInfo& info) {
            info.mNodeID = cNodeID;

            return ErrorEnum::eNone;
        }));

        EXPECT_CALL(mConnection, SubscribeListener).WillOnce(Invoke([this](smclient::ConnectListenerItf& listener) {
            mConnectListener = &listener;

            return ErrorEnum::eNone;
        }));

        EXPECT_CALL(mConnection, UnsubscribeListener).WillRepeatedly(Return(ErrorEnum::eNone));

        ASSERT_TRUE(mStatusHandler.Init(mAllocator, mCurrentNodeInfoProvider, mConnection, mSender).IsNone());
        ASSERT_TRUE(mStatusHandler.Start().IsNone());
        ASSERT_NE(mConnectListener, nullptr);

        ASSERT_TRUE(mStatusHandler.SubscribeListener(mListener).IsNone());
    }

    void Connect(const std::vector<std::string>& itemIDs = {})
    {
        EXPECT_CALL(mSender, SendNodeInstancesStatuses(StatusesAre(itemIDs))).WillOnce(Return(ErrorEnum::eNone));

        mConnectListener->OnConnect();

        Mock::VerifyAndClearExpectations(&mSender);
    }

    void SetNodeStatuses(const char* nodeID, const std::vector<std::string>& itemIDs)
    {
        auto statuses = std::make_unique<InstanceStatusArray>();

        for (const auto& itemID : itemIDs) {
            ASSERT_TRUE(statuses->PushBack(CreateStatus(itemID.c_str(), nodeID)).IsNone());
        }

        ASSERT_TRUE(mStatusHandler.SetNodeInstancesStatuses(nodeID, *statuses).IsNone());
    }

    std::vector<InstanceStatus> GetAll()
    {
        auto statuses = std::make_unique<InstanceStatusArray>();

        EXPECT_TRUE(mStatusHandler.GetAllInstancesStatuses(*statuses).IsNone());

        return std::vector<InstanceStatus>(statuses->begin(), statuses->end());
    }

    void TearDown() override
    {
        EXPECT_TRUE(mStatusHandler.UnsubscribeListener(mListener).IsNone());
        EXPECT_TRUE(mStatusHandler.Stop().IsNone());
    }

    HeapAllocator                                      mAllocator;
    StrictMock<iamclient::CurrentNodeInfoProviderMock> mCurrentNodeInfoProvider;
    StrictMock<ConnectionMock>                         mConnection;
    StrictMock<SenderMock>                             mSender;
    NiceMock<aos::statushandler::ListenerMock>         mListener;
    smclient::ConnectListenerItf*                      mConnectListener {};
    StatusHandler                                      mStatusHandler;
};

/***********************************************************************************************************************
 * Tests
 **********************************************************************************************************************/

TEST_F(SMStatusHandlerTest, StatusesAreNotSentBeforeConnect)
{
    SetNodeStatuses(cNodeID, {"item1"});

    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(CreateStatus("item1", cNodeID, InstanceStateEnum::eFailed)).IsNone());
}

TEST_F(SMStatusHandlerTest, ConnectSendsCurrentNodeListAndRemovesOtherLists)
{
    SetNodeStatuses(cNodeID, {"item1"});
    SetNodeStatuses("node2", {"item2"});
    SetNodeStatuses("", {"item3"});

    Connect({"item1"});

    EXPECT_THAT(GetAll(), ElementsAre(StatusEq("item1", cNodeID)));

    // Empty list is sent too.
    EXPECT_CALL(mSender, SendNodeInstancesStatuses(StatusesAre(std::vector<std::string> {})))
        .WillOnce(Return(ErrorEnum::eNone));

    SetNodeStatuses(cNodeID, {});

    Mock::VerifyAndClearExpectations(&mSender);

    // Reconnect sends the list again.
    Connect();
}

TEST_F(SMStatusHandlerTest, CurrentNodeChangesAreSent)
{
    Connect();

    EXPECT_CALL(mSender, SendNodeInstancesStatuses(StatusesAre(std::vector<std::string> {"item1"})))
        .Times(2)
        .WillRepeatedly(Return(ErrorEnum::eNone));

    // The list is sent even if it is not changed.
    SetNodeStatuses(cNodeID, {"item1"});
    SetNodeStatuses(cNodeID, {"item1"});

    Mock::VerifyAndClearExpectations(&mSender);

    auto status = CreateStatus("item1", cNodeID, InstanceStateEnum::eFailed);

    EXPECT_CALL(mSender, SendInstanceStatus(status)).WillOnce(Return(ErrorEnum::eNone));

    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(status).IsNone());

    // Not changed status is not sent.
    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(status).IsNone());

    // Status of unknown instance is ignored.
    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(CreateStatus("item2", cNodeID)).IsNone());
}

TEST_F(SMStatusHandlerTest, OtherNodesChangesAreNotSent)
{
    Connect();

    SetNodeStatuses("node2", {"item2"});
    SetNodeStatuses("", {"item3"});

    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(CreateStatus("item2", "node2", InstanceStateEnum::eFailed)).IsNone());
    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(CreateStatus("item3", "", InstanceStateEnum::eFailed)).IsNone());

    EXPECT_THAT(GetAll(),
        UnorderedElementsAre(Field(&InstanceStatus::mState, InstanceStateEnum::eFailed),
            Field(&InstanceStatus::mState, InstanceStateEnum::eFailed)));
}

TEST_F(SMStatusHandlerTest, SendErrorsAreNotReturned)
{
    EXPECT_CALL(mSender, SendNodeInstancesStatuses).WillOnce(Return(ErrorEnum::eFailed));

    mConnectListener->OnConnect();

    EXPECT_CALL(mSender, SendNodeInstancesStatuses).WillOnce(Return(ErrorEnum::eFailed));

    SetNodeStatuses(cNodeID, {"item1"});

    EXPECT_CALL(mSender, SendInstanceStatus).WillOnce(Return(ErrorEnum::eFailed));

    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(CreateStatus("item1", cNodeID, InstanceStateEnum::eFailed)).IsNone());
}

TEST_F(SMStatusHandlerTest, StatusesAreNotSentAfterStop)
{
    Connect();

    ASSERT_TRUE(mStatusHandler.Stop().IsNone());

    SetNodeStatuses(cNodeID, {"item1"});

    ASSERT_TRUE(mStatusHandler.SetInstanceStatus(CreateStatus("item1", cNodeID, InstanceStateEnum::eFailed)).IsNone());
}

TEST(SMStatusHandlerInitTest, InitFailsOnNodeInfoError)
{
    HeapAllocator                                      allocator;
    StrictMock<iamclient::CurrentNodeInfoProviderMock> currentNodeInfoProvider;
    StrictMock<ConnectionMock>                         connection;
    StrictMock<SenderMock>                             sender;
    auto                                               handler = std::make_unique<StatusHandler>();

    EXPECT_CALL(currentNodeInfoProvider, GetCurrentNodeInfo).WillOnce(Return(ErrorEnum::eFailed));

    EXPECT_TRUE(handler->Init(allocator, currentNodeInfoProvider, connection, sender).Is(ErrorEnum::eFailed));
}

} // namespace aos::sm::statushandler
