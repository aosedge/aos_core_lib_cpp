/*
 * Copyright (C) 2026 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/common/tools/logger.hpp>

#include "statushandler.hpp"

namespace aos::cm::statushandler {

/***********************************************************************************************************************
 * Public
 **********************************************************************************************************************/

Error StatusHandler::Init(
    AllocatorItf& allocator, SenderItf& sender, nodeinfoprovider::NodeInfoProviderItf& nodeInfoProvider)
{
    LOG_DBG() << "Init status handler";

    mAllocator        = &allocator;
    mSender           = &sender;
    mNodeInfoProvider = &nodeInfoProvider;

    return ErrorEnum::eNone;
}

Error StatusHandler::Start()
{
    LOG_DBG() << "Start status handler";

    {
        LockGuard lock {mNodesMutex};

        mConnectedNodes.Clear();
    }

    if (auto err = mNodeInfoProvider->SubscribeListener(*this); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    NodeIDArray nodeIDs;

    if (auto err = mNodeInfoProvider->GetAllNodeIDs(nodeIDs); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    for (const auto& nodeID : nodeIDs) {
        auto nodeInfo = MakeUnique<UnitNodeInfo>(mAllocator);
        if (!nodeInfo) {
            return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
        }

        if (auto err = mNodeInfoProvider->GetNodeInfo(nodeID, *nodeInfo); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }

        if (!nodeInfo->mIsConnected) {
            continue;
        }

        LockGuard lock {mNodesMutex};

        if (!mConnectedNodes.Contains(nodeID)) {
            if (auto err = mConnectedNodes.PushBack(nodeID); !err.IsNone()) {
                return AOS_ERROR_WRAP(err);
            }
        }
    }

    return ErrorEnum::eNone;
}

Error StatusHandler::Stop()
{
    LOG_DBG() << "Stop status handler";

    if (auto err = mNodeInfoProvider->UnsubscribeListener(*this); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    LockGuard lock {mNodesMutex};

    mConnectedNodes.Clear();

    return ErrorEnum::eNone;
}

Error StatusHandler::SetInstanceStatus(const InstanceStatus& status)
{
    LockGuard sendLock {mSendMutex};

    auto [changed, err] = UpdateInstanceStatus(status);
    if (!err.IsNone()) {
        return err;
    }

    if (!changed) {
        return ErrorEnum::eNone;
    }

    // Status without node ID (e.g. instance failed to be scheduled) is sent to all nodes.
    for (const auto& nodeID : GetConnectedNodes(status.mNodeID)) {
        if (err = mSender->SendInstanceStatus(nodeID, status); !err.IsNone()) {
            LOG_ERR() << "Can't send instance status" << Log::Field("nodeID", nodeID)
                      << Log::Field("ident", static_cast<const InstanceIdent&>(status)) << Log::Field(err);
        }
    }

    return ErrorEnum::eNone;
}

Error StatusHandler::SetNodeInstancesStatuses(const String& nodeID, const Array<InstanceStatus>& statuses)
{
    LockGuard sendLock {mSendMutex};

    if (auto err = ReplaceStatuses(nodeID, false, statuses); !err.IsNone()) {
        return err;
    }

    // Other nodes receive the full snapshot, so they also drop statuses of instances removed from the node.
    for (const auto& dstNodeID : GetConnectedNodes(nodeID)) {
        if (auto err = SendOtherNodesInstancesStatuses(dstNodeID); !err.IsNone()) {
            LOG_ERR() << "Can't send other nodes instances statuses" << Log::Field("nodeID", dstNodeID)
                      << Log::Field(err);
        }
    }

    return ErrorEnum::eNone;
}

/***********************************************************************************************************************
 * Private
 **********************************************************************************************************************/

void StatusHandler::OnNodeInfoChanged(const UnitNodeInfo& info)
{
    {
        LockGuard lock {mNodesMutex};

        auto wasConnected = mConnectedNodes.Contains(info.mNodeID);

        if (wasConnected == info.mIsConnected) {
            return;
        }

        LOG_DBG() << "Node connection changed" << Log::Field("nodeID", info.mNodeID)
                  << Log::Field("connected", info.mIsConnected);

        if (!info.mIsConnected) {
            mConnectedNodes.Remove(info.mNodeID);

            return;
        }

        if (auto err = mConnectedNodes.PushBack(info.mNodeID); !err.IsNone()) {
            LOG_ERR() << "Can't add connected node" << Log::Field("nodeID", info.mNodeID) << Log::Field(err);

            return;
        }
    }

    LockGuard sendLock {mSendMutex};

    if (auto err = SendOtherNodesInstancesStatuses(info.mNodeID); !err.IsNone()) {
        LOG_ERR() << "Can't send other nodes instances statuses" << Log::Field("nodeID", info.mNodeID)
                  << Log::Field(err);
    }
}

StatusHandler::NodeIDArray StatusHandler::GetConnectedNodes(const String& exceptNodeID)
{
    LockGuard lock {mNodesMutex};

    auto nodeIDs = mConnectedNodes;

    nodeIDs.Remove(exceptNodeID);

    return nodeIDs;
}

Error StatusHandler::SendOtherNodesInstancesStatuses(const String& nodeID)
{
    auto statuses = MakeUnique<InstanceStatusArray>(mAllocator);
    if (!statuses) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    if (auto err = GetAllInstancesStatuses(*statuses); !err.IsNone()) {
        return err;
    }

    statuses->RemoveIf([&nodeID](const InstanceStatus& status) { return status.mNodeID == nodeID; });

    if (auto err = mSender->SendOtherNodesInstancesStatuses(nodeID, *statuses); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

} // namespace aos::cm::statushandler
