/*
 * Copyright (C) 2026 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <cstring>

#include <core/common/tools/logger.hpp>

#include "statushandler.hpp"

namespace aos::statushandler {

namespace {

/***********************************************************************************************************************
 * Static
 **********************************************************************************************************************/

bool IsStatusChanged(const InstanceStatus& stored, const InstanceStatus& status)
{
    // Error comparison checks only the error value: compare the code and the message too, as they carry details of
    // the failure, e.g. exit code. File name and line number are not compared.
    return !(stored == status && stored.mError.Code() == status.mError.Code()
        && strcmp(stored.mError.Message(), status.mError.Message()) == 0);
}

int GetVisibilityRank(const InstanceStatus& status)
{
    // A status with a node ID wins over a status of an unassigned instance, then an active status wins over a status
    // in any other state.
    return (status.mNodeID.IsEmpty() ? 0 : 2) + (status.mState == InstanceStateEnum::eActive ? 1 : 0);
}

void LogStatusChanged(const InstanceStatus& status)
{
    LOG_DBG() << "Instance status changed" << Log::Field("instance", static_cast<const InstanceIdent&>(status))
              << Log::Field("nodeID", status.mNodeID) << Log::Field("state", status.mState)
              << Log::Field(status.mError);
}

} // namespace

/***********************************************************************************************************************
 * Public
 **********************************************************************************************************************/

Error StatusHandler::GetAllInstancesStatuses(Array<InstanceStatus>& statuses) const
{
    LockGuard lock {mMutex};

    LOG_DBG() << "Get all instances statuses";

    statuses.Clear();

    for (const auto& entry : mStatuses) {
        if (!entry.mVisible) {
            continue;
        }

        if (auto err = statuses.PushBack(entry.mStatus); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    }

    return ErrorEnum::eNone;
}

Error StatusHandler::SubscribeListener(ListenerItf& listener)
{
    LockGuard lock {mUpdateMutex};

    LOG_DBG() << "Subscribe listener";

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
    LockGuard lock {mUpdateMutex};

    LOG_DBG() << "Unsubscribe listener";

    if (mListeners.Remove(&listener) == 0) {
        return AOS_ERROR_WRAP(ErrorEnum::eNotFound);
    }

    return ErrorEnum::eNone;
}

Error StatusHandler::SetNodeInstancesStatuses(const String& nodeID, const Array<InstanceStatus>& statuses)
{
    return Update([&]() { return ReplaceStatuses(nodeID, statuses); });
}

Error StatusHandler::SetInstanceStatus(const InstanceStatus& status)
{
    return Update([&]() {
        bool changed = false;

        return UpdateStatus(status, changed);
    });
}

/***********************************************************************************************************************
 * Protected
 **********************************************************************************************************************/

Error StatusHandler::ReplaceStatuses(const String& nodeID, const Array<InstanceStatus>& statuses)
{
    LOG_DBG() << "Replace node instances statuses" << Log::Field("nodeID", nodeID)
              << Log::Field("count", statuses.Size());

    if (statuses.ContainsIf([&nodeID](const InstanceStatus& status) { return status.mNodeID != nodeID; })) {
        return AOS_ERROR_WRAP(Error(ErrorEnum::eInvalidArgument, "status node ID mismatch"));
    }

    // Check the size before the storage is changed, so the list is never updated partially.
    size_t nodeCount = 0;

    for (const auto& entry : mStatuses) {
        if (entry.mStatus.mNodeID == nodeID) {
            nodeCount++;
        }
    }

    if (mStatuses.Size() - nodeCount + statuses.Size() > mStatuses.MaxSize()) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    RemoveStatuses([&nodeID, &statuses](const InstanceStatus& stored) {
        return stored.mNodeID == nodeID && !statuses.ContainsIf([&stored](const InstanceStatus& status) {
            return static_cast<const InstanceIdent&>(status) == stored;
        });
    });

    for (const auto& status : statuses) {
        auto entry = FindStatus(status, nodeID);

        if (entry == nullptr) {
            if (auto err = mStatuses.EmplaceBack(status); !err.IsNone()) {
                return AOS_ERROR_WRAP(err);
            }

            entry = &mStatuses.Back();
        } else if (IsStatusChanged(entry->mStatus, status)) {
            entry->mStatus = status;
        } else {
            continue;
        }

        entry->mUpdated = true;

        LogStatusChanged(entry->mStatus);
    }

    return ErrorEnum::eNone;
}

Error StatusHandler::UpdateStatus(const InstanceStatus& status, bool& changed)
{
    changed = false;

    auto entry = FindStatus(status, status.mNodeID);
    if (entry == nullptr) {
        // A late status of a removed instance shouldn't add this instance back.
        LOG_DBG() << "Ignore status of unknown instance"
                  << Log::Field("instance", static_cast<const InstanceIdent&>(status))
                  << Log::Field("nodeID", status.mNodeID);

        return ErrorEnum::eNone;
    }

    if (!IsStatusChanged(entry->mStatus, status)) {
        return ErrorEnum::eNone;
    }

    entry->mStatus  = status;
    entry->mUpdated = true;
    changed         = true;

    LogStatusChanged(entry->mStatus);

    return ErrorEnum::eNone;
}

Error StatusHandler::GetNodeStatuses(const String& nodeID, Array<InstanceStatus>& statuses) const
{
    statuses.Clear();

    for (const auto& entry : mStatuses) {
        if (entry.mStatus.mNodeID != nodeID) {
            continue;
        }

        if (auto err = statuses.PushBack(entry.mStatus); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    }

    return ErrorEnum::eNone;
}

Error StatusHandler::GetNodeIDs(Array<StaticString<cIDLen>>& nodeIDs) const
{
    nodeIDs.Clear();

    for (const auto& entry : mStatuses) {
        const auto& nodeID = entry.mStatus.mNodeID;

        if (nodeID.IsEmpty() || nodeIDs.Contains(nodeID)) {
            continue;
        }

        if (auto err = nodeIDs.PushBack(nodeID); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    }

    return ErrorEnum::eNone;
}

/***********************************************************************************************************************
 * Private
 **********************************************************************************************************************/

StatusHandler::StatusEntry* StatusHandler::FindStatus(const InstanceIdent& instance, const String& nodeID)
{
    auto it = mStatuses.FindIf([&instance, &nodeID](const StatusEntry& entry) {
        return entry.mStatus.mNodeID == nodeID && static_cast<const InstanceIdent&>(entry.mStatus) == instance;
    });

    return it == mStatuses.end() ? nullptr : it;
}

void StatusHandler::MarkInstanceUpdated(const InstanceIdent& instance)
{
    for (auto& entry : mStatuses) {
        if (static_cast<const InstanceIdent&>(entry.mStatus) == instance) {
            entry.mUpdated = true;
        }
    }
}

void StatusHandler::UpdateVisibility()
{
    for (const auto& entry : mStatuses) {
        if (entry.mUpdated) {
            UpdateInstanceVisibility(entry.mStatus);
        }
    }
}

void StatusHandler::UpdateInstanceVisibility(const InstanceIdent& instance)
{
    StatusEntry* visible = nullptr;
    StatusEntry* best    = nullptr;

    for (auto& entry : mStatuses) {
        if (static_cast<const InstanceIdent&>(entry.mStatus) != instance) {
            continue;
        }

        if (entry.mVisible) {
            visible = &entry;
        }

        if (best == nullptr || GetVisibilityRank(entry.mStatus) > GetVisibilityRank(best->mStatus)) {
            best = &entry;
        }
    }

    if (best == nullptr) {
        return;
    }

    // Keep the visible status if no other status wins over it.
    if (visible != nullptr && GetVisibilityRank(visible->mStatus) == GetVisibilityRank(best->mStatus)) {
        best = visible;
    }

    best->mNotify = best != visible || best->mUpdated;

    for (auto& entry : mStatuses) {
        if (static_cast<const InstanceIdent&>(entry.mStatus) == instance) {
            entry.mVisible = &entry == best;
            entry.mUpdated = false;
        }
    }
}

void StatusHandler::NotifyListeners()
{
    // The storage is changed only under the update lock, which is held here, so it is safe to read it without the
    // storage lock.
    for (auto& entry : mStatuses) {
        if (!entry.mNotify) {
            continue;
        }

        entry.mNotify = false;

        for (auto* listener : mListeners) {
            listener->OnInstanceStatusChanged(entry.mStatus);
        }
    }
}

void StatusHandler::LogStatusRemoved(const InstanceStatus& status) const
{
    LOG_DBG() << "Remove instance status" << Log::Field("instance", static_cast<const InstanceIdent&>(status))
              << Log::Field("nodeID", status.mNodeID);
}

} // namespace aos::statushandler
