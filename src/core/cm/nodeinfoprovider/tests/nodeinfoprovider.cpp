/*
 * Copyright (C) 2025 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include <core/common/tests/mocks/nodeinfoprovidermock.hpp>
#include <core/common/tests/stubs/nodeinfoproviderstub.hpp>
#include <core/common/tests/stubs/testallocator.hpp>
#include <core/common/tests/utils/log.hpp>
#include <core/common/tests/utils/utils.hpp>
#include <core/common/tools/heapallocator.hpp>

#include <core/cm/nodeinfoprovider/nodeinfoprovider.hpp>

using namespace testing;

namespace aos::cm::nodeinfoprovider {
namespace {
/***********************************************************************************************************************
 * Static
 **********************************************************************************************************************/

std::unique_ptr<NodeInfo> CreateNodeInfo(
    const String& nodeID, const NodeStateEnum state, bool isConnected, bool hasSMComponent = true)
{
    auto nodeInfo = std::make_unique<NodeInfo>();

    nodeInfo->mNodeID      = nodeID;
    nodeInfo->mState       = state;
    nodeInfo->mIsConnected = isConnected;

    if (hasSMComponent) {
        nodeInfo->mAttrs.PushBack({cAttrAosComponents, "sm"});
    }

    return nodeInfo;
}

/***********************************************************************************************************************
 * Stubs
 **********************************************************************************************************************/

class NodeInfoListenerStub : public NodeInfoListenerItf {
public:
    void OnNodeInfoChanged(const UnitNodeInfo& info) override
    {
        std::lock_guard lock {mMutex};

        LOG_DBG() << "Received node info change" << Log::Field("nodeID", info.mNodeID)
                  << Log::Field("state", info.mState);

        mReceivedInfos.push_back(info);

        mCondVar.notify_all();
    }

    bool Wait(const Duration& timeout, UnitNodeInfo& info)
    {
        std::unique_lock<std::mutex> lock {mMutex};

        if (!mCondVar.wait_for(lock, std::chrono::milliseconds(timeout.Milliseconds()),
                [this]() { return !mReceivedInfos.empty(); })) {
            return false;
        }

        info = std::move(mReceivedInfos.front());
        mReceivedInfos.erase(mReceivedInfos.begin());

        return true;
    }

private:
    std::mutex                mMutex;
    std::condition_variable   mCondVar;
    std::vector<UnitNodeInfo> mReceivedInfos;
};

class CMNodeInfoProviderErrorsTest : public Test {
protected:
    void SetUp() override
    {
        tests::utils::InitLog();

        auto err = mNodeInfoProvider.Init(mAllocator, Config {Time::cDay}, mIAMNodeInfoProvider);
        ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
    }

    void ExpectNodeIDs(size_t count)
    {
        EXPECT_CALL(mIAMNodeInfoProvider, GetAllNodeIDs).WillOnce(Invoke([count](Array<StaticString<cIDLen>>& ids) {
            for (size_t i = 0; i < count; ++i) {
                if (auto err = ids.EmplaceBack(("node" + std::to_string(i)).c_str()); !err.IsNone()) {
                    return err;
                }
            }

            return Error(ErrorEnum::eNone);
        }));
    }

    void ExpectNodeInfos()
    {
        EXPECT_CALL(mIAMNodeInfoProvider, GetNodeInfo)
            .WillRepeatedly(Invoke([](const String& nodeID, NodeInfo& nodeInfo) {
                nodeInfo              = NodeInfo {};
                nodeInfo.mNodeID      = nodeID;
                nodeInfo.mState       = NodeStateEnum::eAttached;
                nodeInfo.mIsConnected = false;

                return ErrorEnum::eNone;
            }));
    }

    tests::TestAllocator mAllocator;

    StrictMock<iamclient::NodeInfoProviderMock> mIAMNodeInfoProvider;
    NodeInfoListenerStub                        mListener;
    NodeInfoProvider                            mNodeInfoProvider;
};

} // namespace

/***********************************************************************************************************************
 * Suite
 **********************************************************************************************************************/

class CMNodeInfoProviderTest : public Test {
protected:
    void SetUp() override { tests::utils::InitLog(); }

    // mAllocator must be declared (and therefore destroyed) after any member that allocates from it, since
    // members are destroyed in reverse declaration order.
    HeapAllocator mAllocator;

    iamclient::NodeInfoProviderStub mIAMNodeInfoProvider;
    NodeInfoListenerStub            mListener;
    Config                          mConfig {Time::cMilliseconds * 100};
    NodeInfoProvider                mNodeInfoProvider;
};

/***********************************************************************************************************************
 * Tests
 **********************************************************************************************************************/

TEST_F(CMNodeInfoProviderTest, KnownInstancesAreProcessedOnStart)
{
    mConfig.mSMConnectionTimeout = Time::cSeconds;

    const std::array cNodes = {
        CreateNodeInfo("node1", NodeStateEnum::eAttached, true),
        CreateNodeInfo("node2", NodeStateEnum::eAttached, true),
    };

    for (const auto& node : cNodes) {
        mIAMNodeInfoProvider.SetNodeInfo(*node);
    }

    auto err = mNodeInfoProvider.Init(mAllocator, mConfig, mIAMNodeInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mNodeInfoProvider.SubscribeListener(mListener);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mNodeInfoProvider.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    for (const auto& node : cNodes) {
        err = mNodeInfoProvider.OnSMInfoReceived(SMInfo {node->mNodeID, {}, {}});
        EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
    }

    for (const auto& node : cNodes) {
        auto receivedInfo = std::make_unique<UnitNodeInfo>();

        EXPECT_TRUE(mListener.Wait(2 * mConfig.mSMConnectionTimeout, *receivedInfo))
            << "Timeout waiting for node info change";
        EXPECT_STREQ(receivedInfo->mNodeID.CStr(), node->mNodeID.CStr());
        EXPECT_EQ(receivedInfo->mState, NodeStateEnum::eAttached);
        EXPECT_TRUE(receivedInfo->mIsConnected);
    }

    err = mNodeInfoProvider.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(CMNodeInfoProviderTest, GetAllNodeIDs)
{
    auto ids = std::make_unique<StaticArray<StaticString<cIDLen>, cMaxNumNodes>>();

    auto err = mNodeInfoProvider.GetAllNodeIDs(*ids);
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
    EXPECT_EQ(ids->Size(), 0);

    mIAMNodeInfoProvider.SetNodeInfo(*CreateNodeInfo("node1", NodeStateEnum::eAttached, true));
    mIAMNodeInfoProvider.SetNodeInfo(*CreateNodeInfo("node2", NodeStateEnum::eAttached, true));

    err = mNodeInfoProvider.Init(mAllocator, mConfig, mIAMNodeInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mNodeInfoProvider.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mNodeInfoProvider.GetAllNodeIDs(*ids);
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(ids->Size(), 2);
    EXPECT_STREQ((*ids)[0].CStr(), "node1");
    EXPECT_STREQ((*ids)[1].CStr(), "node2");

    err = mNodeInfoProvider.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(CMNodeInfoProviderTest, GetNodeInfo)
{
    mIAMNodeInfoProvider.SetNodeInfo(*CreateNodeInfo("node1", NodeStateEnum::eAttached, true));
    mIAMNodeInfoProvider.SetNodeInfo(*CreateNodeInfo("node2", NodeStateEnum::eAttached, true));

    auto err = mNodeInfoProvider.Init(mAllocator, Config {Time::cDay}, mIAMNodeInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mNodeInfoProvider.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    auto nodeInfo = std::make_unique<UnitNodeInfo>();

    err = mNodeInfoProvider.GetNodeInfo("node1", *nodeInfo);
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
    EXPECT_STREQ(nodeInfo->mNodeID.CStr(), "node1");
    EXPECT_EQ(nodeInfo->mState, NodeStateEnum::eAttached);
    EXPECT_FALSE(nodeInfo->mIsConnected);

    err = mNodeInfoProvider.GetNodeInfo("node2", *nodeInfo);
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
    EXPECT_STREQ(nodeInfo->mNodeID.CStr(), "node2");
    EXPECT_EQ(nodeInfo->mState, NodeStateEnum::eAttached);
    EXPECT_FALSE(nodeInfo->mIsConnected);

    err = mNodeInfoProvider.GetNodeInfo("node3", *nodeInfo);
    EXPECT_TRUE(err.Is(ErrorEnum::eNotFound)) << tests::utils::ErrorToStr(err);

    err = mNodeInfoProvider.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(CMNodeInfoProviderTest, NodeWithoutSMComponent)
{
    auto nodeInfo = CreateNodeInfo("node1", NodeStateEnum::eAttached, true, false);

    auto err = mNodeInfoProvider.Init(mAllocator, mConfig, mIAMNodeInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mNodeInfoProvider.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mNodeInfoProvider.SubscribeListener(mListener);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    mIAMNodeInfoProvider.SetNodeInfo(*nodeInfo);
    mIAMNodeInfoProvider.NotifyNodeInfoChanged(*nodeInfo);

    auto receivedInfo = std::make_unique<UnitNodeInfo>();
    EXPECT_TRUE(mListener.Wait(Time::cSeconds * 2, *receivedInfo)) << "Timeout waiting for node info change";
    EXPECT_STREQ(receivedInfo->mNodeID.CStr(), nodeInfo->mNodeID.CStr());
    EXPECT_EQ(receivedInfo->mState, NodeStateEnum::eAttached);
    EXPECT_TRUE(receivedInfo->mIsConnected);

    err = mNodeInfoProvider.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(CMNodeInfoProviderTest, NodeWithSMComponent)
{
    const std::array cNodeInfos = {
        CreateNodeInfo("node1", NodeStateEnum::eAttached, false),
        CreateNodeInfo("node2", NodeStateEnum::eError, false),
    };

    auto err = mNodeInfoProvider.Init(mAllocator, mConfig, mIAMNodeInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mNodeInfoProvider.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mNodeInfoProvider.SubscribeListener(mListener);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    for (const auto& nodeInfo : cNodeInfos) {
        mIAMNodeInfoProvider.SetNodeInfo(*nodeInfo);
        mIAMNodeInfoProvider.NotifyNodeInfoChanged(*nodeInfo);

        auto receivedInfo = std::make_unique<UnitNodeInfo>();
        EXPECT_TRUE(mListener.Wait(Time::cSeconds * 2, *receivedInfo)) << "Timeout waiting for node info change";
        EXPECT_STREQ(receivedInfo->mNodeID.CStr(), nodeInfo->mNodeID.CStr());
        EXPECT_EQ(receivedInfo->mState, NodeStateEnum::eError);
        EXPECT_FALSE(receivedInfo->mIsConnected);

        const auto onlineNodeInfo = CreateNodeInfo(nodeInfo->mNodeID, NodeStateEnum::eAttached, true);

        mIAMNodeInfoProvider.SetNodeInfo(*onlineNodeInfo);
        mIAMNodeInfoProvider.NotifyNodeInfoChanged(*onlineNodeInfo);

        // No SM info received yet, so state should be error on timeout expiry

        receivedInfo = std::make_unique<UnitNodeInfo>();
        EXPECT_TRUE(mListener.Wait(Time::cSeconds * 2, *receivedInfo)) << "Timeout waiting for node info change";
        EXPECT_STREQ(receivedInfo->mNodeID.CStr(), nodeInfo->mNodeID.CStr());
        EXPECT_EQ(receivedInfo->mState, NodeStateEnum::eError);

        // Now SM info is received, state should change to the IAM provided one (online)

        err = mNodeInfoProvider.OnSMInfoReceived(SMInfo {nodeInfo->mNodeID, {}, {}});
        EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
        receivedInfo = std::make_unique<UnitNodeInfo>();
        EXPECT_TRUE(mListener.Wait(Time::cSeconds * 2, *receivedInfo)) << "Timeout waiting for node info change";
        EXPECT_STREQ(receivedInfo->mNodeID.CStr(), nodeInfo->mNodeID.CStr());
        EXPECT_EQ(receivedInfo->mState, NodeStateEnum::eAttached);
        EXPECT_TRUE(receivedInfo->mIsConnected);

        // On SM disconnection, an immediate notification should be sent with isConnected = false

        mNodeInfoProvider.OnSMDisconnected(nodeInfo->mNodeID, ErrorEnum::eNone);
        receivedInfo = std::make_unique<UnitNodeInfo>();
        EXPECT_TRUE(mListener.Wait(Time::cSeconds * 2, *receivedInfo)) << "Timeout waiting for node info change";
        EXPECT_STREQ(receivedInfo->mNodeID.CStr(), nodeInfo->mNodeID.CStr());
        EXPECT_FALSE(receivedInfo->mIsConnected);
    }

    err = mNodeInfoProvider.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(CMNodeInfoProviderTest, NodeSetToOnlineIfBothIAMAndSMAreReceived)
{
    mConfig.mSMConnectionTimeout = 2 * Time::cSeconds;

    const auto cWaitTimedout  = mConfig.mSMConnectionTimeout + Time::cSeconds;
    const auto cWaitImmediate = Time::cSeconds / 10;

    auto cNodeInfo = CreateNodeInfo("node1", NodeStateEnum::eAttached, false);

    auto err = mNodeInfoProvider.Init(mAllocator, mConfig, mIAMNodeInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mNodeInfoProvider.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mNodeInfoProvider.SubscribeListener(mListener);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    auto receivedInfo = std::make_unique<UnitNodeInfo>();

    err = mNodeInfoProvider.OnSMInfoReceived(SMInfo {cNodeInfo->mNodeID, {}, {}});
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_TRUE(mListener.Wait(cWaitTimedout, *receivedInfo)) << "Timeout waiting for node info change";
    EXPECT_STREQ(receivedInfo->mNodeID.CStr(), cNodeInfo->mNodeID.CStr());
    EXPECT_EQ(receivedInfo->mState, NodeStateEnum::eError);
    EXPECT_FALSE(receivedInfo->mIsConnected);

    mIAMNodeInfoProvider.SetNodeInfo(*cNodeInfo);
    mIAMNodeInfoProvider.NotifyNodeInfoChanged(*cNodeInfo);

    receivedInfo = std::make_unique<UnitNodeInfo>();
    EXPECT_TRUE(mListener.Wait(cWaitImmediate, *receivedInfo)) << "Timeout waiting for node info change";
    EXPECT_STREQ(receivedInfo->mNodeID.CStr(), cNodeInfo->mNodeID.CStr());
    EXPECT_EQ(receivedInfo->mState, NodeStateEnum::eAttached);
    EXPECT_TRUE(receivedInfo->mIsConnected);

    err = mNodeInfoProvider.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(CMNodeInfoProviderTest, NodeSetToUnprovisionedIfSMNotConnectedButNodeInfoReceivedFromIAM)
{
    mConfig.mSMConnectionTimeout = 2 * Time::cSeconds;

    const auto cWaitTimedout = mConfig.mSMConnectionTimeout + Time::cSeconds;

    auto cNodeInfo = CreateNodeInfo("node1", NodeStateEnum::eUnprovisioned, true);

    auto err = mNodeInfoProvider.Init(mAllocator, mConfig, mIAMNodeInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mNodeInfoProvider.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mNodeInfoProvider.SubscribeListener(mListener);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    auto receivedInfo = std::make_unique<UnitNodeInfo>();

    mIAMNodeInfoProvider.SetNodeInfo(*cNodeInfo);
    mIAMNodeInfoProvider.NotifyNodeInfoChanged(*cNodeInfo);

    EXPECT_TRUE(mListener.Wait(cWaitTimedout, *receivedInfo)) << "Timeout waiting for node info change";
    EXPECT_STREQ(receivedInfo->mNodeID.CStr(), cNodeInfo->mNodeID.CStr());
    EXPECT_EQ(receivedInfo->mState, NodeStateEnum::eUnprovisioned);
    EXPECT_TRUE(receivedInfo->mIsConnected);

    err = mNodeInfoProvider.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(CMNodeInfoProviderTest, ProvisionedNodeIsNotWaitedForSMInfo)
{
    mConfig.mSMConnectionTimeout = 2 * Time::cSeconds;

    const auto cWaitTimedout = mConfig.mSMConnectionTimeout + Time::cSeconds;

    auto cNodeInfo = CreateNodeInfo("node1", NodeStateEnum::eProvisioned, true);

    auto err = mNodeInfoProvider.Init(mAllocator, mConfig, mIAMNodeInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mNodeInfoProvider.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mNodeInfoProvider.SubscribeListener(mListener);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    auto receivedInfo = std::make_unique<UnitNodeInfo>();

    mIAMNodeInfoProvider.SetNodeInfo(*cNodeInfo);
    mIAMNodeInfoProvider.NotifyNodeInfoChanged(*cNodeInfo);

    EXPECT_TRUE(mListener.Wait(cWaitTimedout, *receivedInfo)) << "Timeout waiting for node info change";
    EXPECT_STREQ(receivedInfo->mNodeID.CStr(), cNodeInfo->mNodeID.CStr());
    EXPECT_EQ(receivedInfo->mState, NodeStateEnum::eProvisioned);
    EXPECT_TRUE(receivedInfo->mIsConnected);

    err = mNodeInfoProvider.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(CMNodeInfoProviderTest, NotifySubscribersOnceSMInfoReceived)
{
    const auto cNodeInfo = CreateNodeInfo("node1", NodeStateEnum::eAttached, false);

    auto err = mNodeInfoProvider.Init(mAllocator, mConfig, mIAMNodeInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mNodeInfoProvider.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mNodeInfoProvider.SubscribeListener(mListener);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    mIAMNodeInfoProvider.SetNodeInfo(*cNodeInfo);
    mIAMNodeInfoProvider.NotifyNodeInfoChanged(*cNodeInfo);

    const auto onlineNodeInfo = CreateNodeInfo(cNodeInfo->mNodeID, NodeStateEnum::eAttached, true);

    mIAMNodeInfoProvider.SetNodeInfo(*onlineNodeInfo);
    mIAMNodeInfoProvider.NotifyNodeInfoChanged(*onlineNodeInfo);

    err = mNodeInfoProvider.OnSMInfoReceived(SMInfo {cNodeInfo->mNodeID, {}, {}});
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    auto receivedInfo = std::make_unique<UnitNodeInfo>();

    EXPECT_TRUE(mListener.Wait(mConfig.mSMConnectionTimeout / 3, *receivedInfo))
        << "Timeout waiting for node info change";
    EXPECT_STREQ(receivedInfo->mNodeID.CStr(), cNodeInfo->mNodeID.CStr());
    EXPECT_EQ(receivedInfo->mState, NodeStateEnum::eAttached);
    EXPECT_TRUE(receivedInfo->mIsConnected);

    err = mNodeInfoProvider.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(CMNodeInfoProviderErrorsTest, StartErrors)
{
    mAllocator.FailAll();

    auto err = mNodeInfoProvider.Start();
    EXPECT_TRUE(err.Is(ErrorEnum::eNoMemory)) << tests::utils::ErrorToStr(err);

    mAllocator.Reset();

    EXPECT_CALL(mIAMNodeInfoProvider, GetAllNodeIDs).WillOnce(Return(ErrorEnum::eFailed));

    err = mNodeInfoProvider.Start();
    EXPECT_TRUE(err.Is(ErrorEnum::eFailed)) << tests::utils::ErrorToStr(err);

    ExpectNodeIDs(1);
    mAllocator.FailAt(1, tests::TestAllocator::cUnlimited);

    err = mNodeInfoProvider.Start();
    EXPECT_TRUE(err.Is(ErrorEnum::eNoMemory)) << tests::utils::ErrorToStr(err);

    mAllocator.Reset();

    ExpectNodeIDs(1);
    EXPECT_CALL(mIAMNodeInfoProvider, GetNodeInfo).WillOnce(Return(ErrorEnum::eNotFound));

    err = mNodeInfoProvider.Start();
    EXPECT_TRUE(err.Is(ErrorEnum::eNotFound)) << tests::utils::ErrorToStr(err);

    // Subscribe error, cache stays filled with all nodes

    iamclient::NodeInfoListenerItf* iamListener = nullptr;

    ExpectNodeIDs(cMaxNumNodes);
    ExpectNodeInfos();
    EXPECT_CALL(mIAMNodeInfoProvider, SubscribeListener)
        .WillOnce(Invoke([&iamListener](iamclient::NodeInfoListenerItf& listener) {
            iamListener = &listener;

            return ErrorEnum::eTimeout;
        }));

    err = mNodeInfoProvider.Start();
    EXPECT_TRUE(err.Is(ErrorEnum::eTimeout)) << tests::utils::ErrorToStr(err);

    ExpectNodeIDs(1);

    err = mNodeInfoProvider.Start();
    EXPECT_TRUE(err.Is(ErrorEnum::eNoMemory)) << tests::utils::ErrorToStr(err);

    StaticArray<StaticString<cIDLen>, 1> ids;

    err = mNodeInfoProvider.GetAllNodeIDs(ids);
    EXPECT_TRUE(err.Is(ErrorEnum::eNoMemory)) << tests::utils::ErrorToStr(err);

    err = mNodeInfoProvider.SubscribeListener(mListener);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    // Unknown nodes can't be added to the full cache

    mNodeInfoProvider.OnSMConnected("unknown");
    mNodeInfoProvider.OnSMDisconnected("unknown", ErrorEnum::eNone);

    err = mNodeInfoProvider.OnSMInfoReceived(SMInfo {"unknown", {}, {}});
    EXPECT_TRUE(err.Is(ErrorEnum::eFailed)) << tests::utils::ErrorToStr(err);

    ASSERT_NE(iamListener, nullptr);

    auto unknownNodeInfo = std::make_unique<NodeInfo>();

    unknownNodeInfo->mNodeID = "unknown";

    iamListener->OnNodeInfoChanged(*unknownNodeInfo);

    auto nodeInfo = std::make_unique<UnitNodeInfo>();

    EXPECT_TRUE(mNodeInfoProvider.GetNodeInfo("unknown", *nodeInfo).Is(ErrorEnum::eNotFound));
    EXPECT_FALSE(mListener.Wait(Time::cMilliseconds, *nodeInfo)) << "No notification expected";
}

TEST_F(CMNodeInfoProviderErrorsTest, StartStopWrongState)
{
    auto err = mNodeInfoProvider.Stop();
    EXPECT_TRUE(err.Is(ErrorEnum::eWrongState)) << tests::utils::ErrorToStr(err);

    ExpectNodeIDs(0);
    EXPECT_CALL(mIAMNodeInfoProvider, SubscribeListener).WillOnce(Return(ErrorEnum::eNone));

    err = mNodeInfoProvider.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mNodeInfoProvider.Start();
    EXPECT_TRUE(err.Is(ErrorEnum::eWrongState)) << tests::utils::ErrorToStr(err);

    EXPECT_CALL(mIAMNodeInfoProvider, UnsubscribeListener).WillOnce(Return(ErrorEnum::eFailed));

    err = mNodeInfoProvider.Stop();
    EXPECT_TRUE(err.Is(ErrorEnum::eFailed)) << tests::utils::ErrorToStr(err);

    EXPECT_CALL(mIAMNodeInfoProvider, UnsubscribeListener).WillOnce(Return(ErrorEnum::eNone));

    err = mNodeInfoProvider.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(CMNodeInfoProviderErrorsTest, SubscribeUnsubscribeListener)
{
    auto err = mNodeInfoProvider.SubscribeListener(mListener);
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mNodeInfoProvider.SubscribeListener(mListener);
    EXPECT_TRUE(err.Is(ErrorEnum::eAlreadyExist)) << tests::utils::ErrorToStr(err);

    err = mNodeInfoProvider.UnsubscribeListener(mListener);
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mNodeInfoProvider.UnsubscribeListener(mListener);
    EXPECT_TRUE(err.Is(ErrorEnum::eNotFound)) << tests::utils::ErrorToStr(err);
}

TEST_F(CMNodeInfoProviderErrorsTest, NotifyNoMemory)
{
    auto err = mNodeInfoProvider.SubscribeListener(mListener);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    mNodeInfoProvider.OnSMConnected("node1");
    mNodeInfoProvider.OnSMConnected("node1");

    auto nodeInfo = std::make_unique<UnitNodeInfo>();

    mAllocator.FailAll();

    mNodeInfoProvider.OnSMDisconnected("node1", ErrorEnum::eNone);

    mAllocator.Reset();

    EXPECT_FALSE(mListener.Wait(Time::cMilliseconds, *nodeInfo)) << "No notification expected without memory";

    mNodeInfoProvider.OnSMDisconnected("node1", ErrorEnum::eNone);

    ASSERT_TRUE(mListener.Wait(Time::cSeconds, *nodeInfo)) << "Notification expected";
    EXPECT_EQ(nodeInfo->mNodeID, "node1");
    EXPECT_FALSE(nodeInfo->mIsConnected);
}

} // namespace aos::cm::nodeinfoprovider
