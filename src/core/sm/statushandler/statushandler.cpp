/*
 * Copyright (C) 2026 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/common/tools/logger.hpp>

#include "statushandler.hpp"

namespace aos::sm::statushandler {

/***********************************************************************************************************************
 * Public
 **********************************************************************************************************************/

Error StatusHandler::Init(AllocatorItf& allocator, const iamclient::CurrentNodeInfoProviderItf& currentNodeInfoProvider,
    smclient::ConnectionItf& connection, SenderItf& sender)
{
    LOG_DBG() << "Init status handler";

    mAllocator  = &allocator;
    mConnection = &connection;
    mSender     = &sender;

    auto nodeInfo = MakeUnique<NodeInfo>(mAllocator);
    if (!nodeInfo) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    if (auto err = currentNodeInfoProvider.GetCurrentNodeInfo(*nodeInfo); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    mNodeID = nodeInfo->mNodeID;

    return ErrorEnum::eNone;
}

Error StatusHandler::Start()
{
    LOG_DBG() << "Start status handler";

    if (auto err = mConnection->SubscribeListener(*this); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error StatusHandler::Stop()
{
    LOG_DBG() << "Stop status handler";

    // Unsubscribe without the lock: it waits for the connect notification in progress, which takes the lock.
    auto err = mConnection->UnsubscribeListener(*this);

    Update([this]() {
        mConnected = false;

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

        if (nodeID != mNodeID || !mConnected) {
            return Error(ErrorEnum::eNone);
        }

        LOG_DBG() << "Send node instances statuses" << Log::Field("count", statuses.Size());

        if (auto err = mSender->SendNodeInstancesStatuses(statuses); !err.IsNone()) {
            LOG_ERR() << "Failed to send node instances statuses" << Log::Field(AOS_ERROR_WRAP(err));
        }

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

        // Other nodes statuses came from CM: send only the current node changes.
        if (status.mNodeID != mNodeID || !mConnected) {
            return Error(ErrorEnum::eNone);
        }

        LOG_DBG() << "Send instance status" << Log::Field("instance", static_cast<const InstanceIdent&>(status));

        if (auto err = mSender->SendInstanceStatus(status); !err.IsNone()) {
            LOG_ERR() << "Failed to send instance status"
                      << Log::Field("instance", static_cast<const InstanceIdent&>(status))
                      << Log::Field(AOS_ERROR_WRAP(err));
        }

        return Error(ErrorEnum::eNone);
    });
}

/***********************************************************************************************************************
 * Private
 **********************************************************************************************************************/

void StatusHandler::OnConnect()
{
    Update([this]() {
        LOG_DBG() << "Connected to CM";

        mConnected = true;

        // CM sends the lists of other nodes and of unassigned instances after connect: remove the stored ones, as the
        // nodes removed while SM was not connected would remain in the storage otherwise.
        RemoveStatuses([this](const InstanceStatus& status) { return status.mNodeID != mNodeID; });

        auto statuses = MakeUnique<InstanceStatusArray>(mAllocator);
        if (!statuses) {
            LOG_ERR() << "Failed to send node instances statuses" << Log::Field(AOS_ERROR_WRAP(ErrorEnum::eNoMemory));

            return Error(ErrorEnum::eNone);
        }

        if (auto err = GetNodeStatuses(mNodeID, *statuses); !err.IsNone()) {
            LOG_ERR() << "Failed to send node instances statuses" << Log::Field(err);

            return Error(ErrorEnum::eNone);
        }

        LOG_DBG() << "Send node instances statuses" << Log::Field("count", statuses->Size());

        if (auto err = mSender->SendNodeInstancesStatuses(*statuses); !err.IsNone()) {
            LOG_ERR() << "Failed to send node instances statuses" << Log::Field(AOS_ERROR_WRAP(err));
        }

        return Error(ErrorEnum::eNone);
    });
}

} // namespace aos::sm::statushandler
