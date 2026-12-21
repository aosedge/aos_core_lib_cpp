/*
 * Copyright (C) 2026 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/common/tools/logger.hpp>

#include "statushandler.hpp"

namespace aos::cm::statushandler {

namespace {

/***********************************************************************************************************************
 * Static
 **********************************************************************************************************************/

bool IsNodeActive(const UnitNodeInfo& info)
{
    // Node info provider reports nodes without SM and unprovisioned nodes as connected: there is no SM to send to.
    return info.mIsConnected && info.ContainsComponent(CoreComponentEnum::eSM)
        && info.mState != NodeStateEnum::eUnprovisioned;
}

} // namespace

/***********************************************************************************************************************
 * Public
 **********************************************************************************************************************/

Error StatusHandler::Init(
    AllocatorItf& allocator, nodeinfoprovider::NodeInfoProviderItf& nodeInfoProvider, SenderItf& sender)
{
    LOG_DBG() << "Init status handler";

    mAllocator        = &allocator;
    mNodeInfoProvider = &nodeInfoProvider;
    mSender           = &sender;

    return ErrorEnum::eNone;
}

Error StatusHandler::Start()
{
    LOG_DBG() << "Start status handler";

    if (auto err = mNodeInfoProvider->SubscribeListener(*this); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error StatusHandler::Stop()
{
    LOG_DBG() << "Stop status handler";

    // Unsubscribe without the lock: node info provider notifies listeners with its lock held.
    auto err = mNodeInfoProvider->UnsubscribeListener(*this);

    Update([this]() {
        mActiveNodes.Clear();

        return ErrorEnum::eNone;
    });

    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error StatusHandler::SetNodeInstancesStatuses(const String& nodeID, const Array<InstanceStatus>& statuses)
{
    return Update([&]() {
        if (auto err = ReplaceStatuses(nodeID, statuses); !err.IsNone()) {
            return err;
        }

        BroadcastNodeStatuses(nodeID, statuses);

        return Error(ErrorEnum::eNone);
    });
}

Error StatusHandler::SetInstanceStatus(const InstanceStatus& status)
{
    return Update([&]() {
        bool changed = false;

        if (auto err = UpdateStatus(status, changed); !err.IsNone() || !changed) {
            return err;
        }

        for (const auto& targetNodeID : mActiveNodes) {
            if (targetNodeID == status.mNodeID) {
                continue;
            }

            LOG_DBG() << "Send instance status" << Log::Field("targetNodeID", targetNodeID)
                      << Log::Field("instance", static_cast<const InstanceIdent&>(status))
                      << Log::Field("nodeID", status.mNodeID);

            if (auto err = mSender->SendInstanceStatus(targetNodeID, status); !err.IsNone()) {
                LOG_ERR() << "Failed to send instance status" << Log::Field("targetNodeID", targetNodeID)
                          << Log::Field("instance", static_cast<const InstanceIdent&>(status))
                          << Log::Field(AOS_ERROR_WRAP(err));
            }
        }

        return Error(ErrorEnum::eNone);
    });
}

Error StatusHandler::SetUnassignedInstancesStatuses(const Array<InstanceStatus>& statuses)
{
    return SetNodeInstancesStatuses("", statuses);
}

/***********************************************************************************************************************
 * Private
 **********************************************************************************************************************/

void StatusHandler::OnNodeInfoChanged(const UnitNodeInfo& info)
{
    // Called under the node info provider lock: node info provider must not be called from here.
    Update([this, &info]() {
        const auto& nodeID    = info.mNodeID;
        auto        isActive  = IsNodeActive(info);
        auto        wasActive = mActiveNodes.Contains(nodeID);

        if (isActive && !wasActive) {
            LOG_DBG() << "Node activated" << Log::Field("nodeID", nodeID);

            if (auto err = mActiveNodes.PushBack(nodeID); !err.IsNone()) {
                LOG_ERR() << "Failed to add active node" << Log::Field("nodeID", nodeID)
                          << Log::Field(AOS_ERROR_WRAP(err));

                return Error(ErrorEnum::eNone);
            }

            // If sending fails, the connection is closed and the lists are sent again on reconnect.
            if (auto err = SendAllStatuses(nodeID); !err.IsNone()) {
                LOG_ERR() << "Failed to send instances statuses" << Log::Field("targetNodeID", nodeID)
                          << Log::Field(err);
            }
        } else if (!isActive && wasActive) {
            LOG_DBG() << "Node deactivated" << Log::Field("nodeID", nodeID);

            mActiveNodes.Remove(nodeID);

            // The node instances statuses received on connect are kept until the node becomes active: remove them
            // only when an active node becomes inactive.
            RemoveStatuses([&nodeID](const InstanceStatus& status) { return status.mNodeID == nodeID; });

            BroadcastNodeStatuses(nodeID, Array<InstanceStatus>());
        }

        return Error(ErrorEnum::eNone);
    });
}

void StatusHandler::BroadcastNodeStatuses(const String& nodeID, const Array<InstanceStatus>& statuses)
{
    for (const auto& targetNodeID : mActiveNodes) {
        if (targetNodeID == nodeID) {
            continue;
        }

        LOG_DBG() << "Send node instances statuses" << Log::Field("targetNodeID", targetNodeID)
                  << Log::Field("nodeID", nodeID) << Log::Field("count", statuses.Size());

        if (auto err = mSender->SendNodeInstancesStatuses(targetNodeID, nodeID, statuses); !err.IsNone()) {
            LOG_ERR() << "Failed to send node instances statuses" << Log::Field("targetNodeID", targetNodeID)
                      << Log::Field("nodeID", nodeID) << Log::Field(AOS_ERROR_WRAP(err));
        }
    }
}

Error StatusHandler::SendAllStatuses(const String& targetNodeID)
{
    // Plus one for the list of unassigned instances.
    StaticArray<StaticString<cIDLen>, cMaxNumNodes + 1> nodeIDs;

    if (auto err = GetNodeIDs(nodeIDs); !err.IsNone()) {
        return err;
    }

    // The list of unassigned instances is always sent, even if it is empty.
    if (auto err = nodeIDs.PushBack(""); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    auto statuses = MakeUnique<InstanceStatusArray>(mAllocator);
    if (!statuses) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    for (const auto& nodeID : nodeIDs) {
        if (nodeID == targetNodeID) {
            continue;
        }

        if (auto err = GetNodeStatuses(nodeID, *statuses); !err.IsNone()) {
            return err;
        }

        LOG_DBG() << "Send node instances statuses" << Log::Field("targetNodeID", targetNodeID)
                  << Log::Field("nodeID", nodeID) << Log::Field("count", statuses->Size());

        if (auto err = mSender->SendNodeInstancesStatuses(targetNodeID, nodeID, *statuses); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    }

    return ErrorEnum::eNone;
}

} // namespace aos::cm::statushandler
