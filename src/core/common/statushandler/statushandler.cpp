/*
 * Copyright (C) 2026 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/common/tools/logger.hpp>

#include "statushandler.hpp"

namespace aos::statushandler {

namespace {

/***********************************************************************************************************************
 * Static
 **********************************************************************************************************************/

bool IsSameInstance(const InstanceStatus& lhs, const InstanceStatus& rhs)
{
    return static_cast<const InstanceIdent&>(lhs) == static_cast<const InstanceIdent&>(rhs);
}

} // namespace

/***********************************************************************************************************************
 * Public
 **********************************************************************************************************************/

Error StatusHandler::GetAllInstancesStatuses(Array<InstanceStatus>& statuses)
{
    LockGuard lock {mMutex};

    LOG_DBG() << "Get all instances statuses" << Log::Field("count", mStatuses.Size());

    if (auto err = statuses.Assign(mStatuses); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error StatusHandler::GetNodeInstancesStatuses(const String& nodeID, Array<InstanceStatus>& statuses)
{
    LockGuard lock {mMutex};

    LOG_DBG() << "Get node instances statuses" << Log::Field("nodeID", nodeID);

    statuses.Clear();

    for (const auto& status : mStatuses) {
        if (status.mNodeID != nodeID) {
            continue;
        }

        if (auto err = statuses.PushBack(status); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    }

    return ErrorEnum::eNone;
}

Error StatusHandler::SubscribeListener(ListenerItf& listener)
{
    LockGuard lock {mMutex};

    LOG_DBG() << "Subscribe instance status listener";

    if (mListeners.Contains(&listener)) {
        return AOS_ERROR_WRAP(ErrorEnum::eAlreadyExist);
    }

    if (auto err = mListeners.PushBack(&listener); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error StatusHandler::UnsubscribeListener(ListenerItf& listener)
{
    LockGuard lock {mMutex};

    LOG_DBG() << "Unsubscribe instance status listener";

    if (mListeners.Remove(&listener) == 0) {
        return AOS_ERROR_WRAP(ErrorEnum::eNotFound);
    }

    return ErrorEnum::eNone;
}

Error StatusHandler::SetInstanceStatus(const InstanceStatus& status)
{
    if (auto [changed, err] = UpdateInstanceStatus(status); !err.IsNone()) {
        return err;
    }

    return ErrorEnum::eNone;
}

Error StatusHandler::SetNodeInstancesStatuses(const String& nodeID, const Array<InstanceStatus>& statuses)
{
    return ReplaceStatuses(nodeID, false, statuses);
}

Error StatusHandler::ClearOrphanStatuses()
{
    LockGuard lock {mMutex};

    auto count = mStatuses.RemoveIf([](const InstanceStatus& status) { return status.mNodeID.IsEmpty(); });

    LOG_DBG() << "Clear orphan statuses" << Log::Field("count", count);

    return ErrorEnum::eNone;
}

/***********************************************************************************************************************
 * Protected
 **********************************************************************************************************************/

RetWithError<bool> StatusHandler::UpdateInstanceStatus(const InstanceStatus& status)
{
    ListenerArray listeners;
    bool          changed {};

    {
        LockGuard lock {mMutex};

        LOG_DBG() << "Update instance status" << Log::Field("ident", static_cast<const InstanceIdent&>(status))
                  << Log::Field("nodeID", status.mNodeID) << Log::Field("state", status.mState);

        Error err;

        if (Tie(changed, err) = StoreStatus(status); !err.IsNone()) {
            return {false, AOS_ERROR_WRAP(err)};
        }

        listeners = mListeners;
    }

    if (changed) {
        NotifyListeners(listeners, status);
    }

    return {changed, ErrorEnum::eNone};
}

Error StatusHandler::ReplaceStatuses(const String& nodeID, bool otherNodes, const Array<InstanceStatus>& statuses)
{
    ListenerArray                       listeners;
    StaticArray<bool, cMaxNumInstances> changed;
    Error                               err;

    auto inScope
        = [&nodeID, otherNodes](const InstanceStatus& status) { return (status.mNodeID == nodeID) != otherNodes; };

    {
        LockGuard lock {mMutex};

        LOG_DBG() << "Replace instances statuses" << Log::Field("nodeID", nodeID)
                  << Log::Field("otherNodes", otherNodes) << Log::Field("count", statuses.Size());

        if (statuses.ContainsIf([&inScope](const InstanceStatus& status) { return !inScope(status); })) {
            return AOS_ERROR_WRAP(Error(ErrorEnum::eInvalidArgument, "status of unexpected node"));
        }

        mStatuses.RemoveIf([&inScope, &statuses](const InstanceStatus& stored) {
            return inScope(stored) && !statuses.ContainsIf([&stored](const InstanceStatus& status) {
                return IsSameInstance(stored, status);
            });
        });

        for (const auto& status : statuses) {
            bool statusChanged {};

            if (Tie(statusChanged, err) = StoreStatus(status); !err.IsNone()) {
                break;
            }

            if (err = changed.PushBack(statusChanged); !err.IsNone()) {
                break;
            }
        }

        listeners = mListeners;
    }

    for (size_t i = 0; i < changed.Size(); i++) {
        if (changed[i]) {
            NotifyListeners(listeners, statuses[i]);
        }
    }

    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

/***********************************************************************************************************************
 * Private
 **********************************************************************************************************************/

RetWithError<bool> StatusHandler::StoreStatus(const InstanceStatus& status)
{
    auto it = mStatuses.FindIf([&status](const InstanceStatus& stored) { return IsSameInstance(stored, status); });
    if (it == mStatuses.end()) {
        if (auto err = mStatuses.PushBack(status); !err.IsNone()) {
            return {false, err};
        }

        return {true, ErrorEnum::eNone};
    }

    if (*it == status) {
        return {false, ErrorEnum::eNone};
    }

    *it = status;

    return {true, ErrorEnum::eNone};
}

void StatusHandler::NotifyListeners(const ListenerArray& listeners, const InstanceStatus& status)
{
    for (auto* listener : listeners) {
        listener->OnInstanceStatusChanged(status);
    }
}

} // namespace aos::statushandler
