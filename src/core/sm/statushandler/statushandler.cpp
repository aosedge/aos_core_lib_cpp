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

Error StatusHandler::Init(AllocatorItf& allocator, const String& nodeID, SenderItf& sender)
{
    LOG_DBG() << "Init status handler" << Log::Field("nodeID", nodeID);

    mAllocator = &allocator;

    if (auto err = mNodeID.Assign(nodeID); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    mSender = &sender;

    return ErrorEnum::eNone;
}

Error StatusHandler::SetInstanceStatus(const InstanceStatus& status)
{
    if (!status.mNodeID.IsEmpty()) {
        return SetStatus(status);
    }

    auto localStatus = MakeUnique<InstanceStatus>(mAllocator, status);
    if (!localStatus) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    localStatus->mNodeID = mNodeID;

    return SetStatus(*localStatus);
}

Error StatusHandler::SetNodeInstancesStatuses(const String& nodeID, const Array<InstanceStatus>& statuses)
{
    if (!nodeID.IsEmpty() && nodeID != mNodeID) {
        return AOS_ERROR_WRAP(Error(ErrorEnum::eInvalidArgument, "not local node"));
    }

    auto localStatuses = MakeUnique<InstanceStatusArray>(mAllocator);
    if (!localStatuses) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    if (auto err = localStatuses->Assign(statuses); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    for (auto& status : *localStatuses) {
        if (status.mNodeID.IsEmpty()) {
            status.mNodeID = mNodeID;
        }
    }

    if (auto err = ReplaceStatuses(mNodeID, false, *localStatuses); !err.IsNone()) {
        return err;
    }

    if (auto err = mSender->SendNodeInstancesStatuses(*localStatuses); !err.IsNone()) {
        LOG_WRN() << "Can't send node instances statuses" << Log::Field(err);
    }

    return ErrorEnum::eNone;
}

Error StatusHandler::SetOtherNodesInstancesStatuses(const Array<InstanceStatus>& statuses)
{
    return ReplaceStatuses(mNodeID, true, statuses);
}

Error StatusHandler::SetOtherNodeInstanceStatus(const InstanceStatus& status)
{
    if (status.mNodeID == mNodeID) {
        return AOS_ERROR_WRAP(Error(ErrorEnum::eInvalidArgument, "local node status"));
    }

    if (auto [changed, err] = UpdateInstanceStatus(status); !err.IsNone()) {
        return err;
    }

    return ErrorEnum::eNone;
}

/***********************************************************************************************************************
 * Private
 **********************************************************************************************************************/

Error StatusHandler::SetStatus(const InstanceStatus& status)
{
    auto [changed, err] = UpdateInstanceStatus(status);
    if (!err.IsNone()) {
        return err;
    }

    // Statuses of other nodes come from CM and must not be sent back.
    if (!changed || status.mNodeID != mNodeID) {
        return ErrorEnum::eNone;
    }

    // CM gets all node statuses on reconnect, so a lost status is not an error.
    if (err = mSender->SendInstanceStatus(status); !err.IsNone()) {
        LOG_WRN() << "Can't send instance status" << Log::Field("ident", static_cast<const InstanceIdent&>(status))
                  << Log::Field(err);
    }

    return ErrorEnum::eNone;
}

} // namespace aos::sm::statushandler
