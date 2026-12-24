/*
 * Copyright (C) 2026 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef AOS_CORE_COMMON_STATUSHANDLER_STATUSHANDLER_HPP_
#define AOS_CORE_COMMON_STATUSHANDLER_STATUSHANDLER_HPP_

#include <core/common/tools/thread.hpp>

#include "itf/statushandler.hpp"

namespace aos::statushandler {

/**
 * Instance status handler.
 *
 * Stores the lists of instances statuses of all nodes and of unassigned instances. An instance status is identified by
 * the instance ident and the node ID. If an instance is present in several lists, only one of its statuses is visible
 * to other modules and listeners.
 */
class StatusHandler : public ProviderItf, public HandlerItf {
public:
    /**
     * Max number of stored statuses: an instance may be present in two lists while it is moved to another node.
     */
    static constexpr auto cMaxNumStatuses = cMaxNumInstances * 2;

    /**
     * Returns visible statuses of all instances of the unit: one status per instance.
     *
     * @param[out] statuses instances statuses.
     * @return Error.
     */
    Error GetAllInstancesStatuses(Array<InstanceStatus>& statuses) const override;

    /**
     * Subscribes instance status listener.
     *
     * @param listener instance status listener.
     * @return Error.
     */
    Error SubscribeListener(ListenerItf& listener) override;

    /**
     * Unsubscribes instance status listener.
     *
     * @param listener instance status listener.
     * @return Error.
     */
    Error UnsubscribeListener(ListenerItf& listener) override;

    /**
     * Replaces the list of instances statuses of the specified node.
     *
     * @param nodeID node ID, empty for the list of unassigned instances.
     * @param statuses node instances statuses.
     * @return Error.
     */
    Error SetNodeInstancesStatuses(const String& nodeID, const Array<InstanceStatus>& statuses) override;

    /**
     * Updates status of the instance that is already in the list of the status node.
     *
     * @param status instance status.
     * @return Error.
     */
    Error SetInstanceStatus(const InstanceStatus& status) override;

protected:
    /**
     * Performs an update of the storage.
     *
     * The update is called with the storage locked, and the updates are serialized. Listeners are notified about the
     * changed visible statuses after the storage is unlocked. Methods below are called from the update only.
     *
     * @param update update function.
     * @return Error.
     */
    template <typename F>
    Error Update(F update)
    {
        LockGuard updateLock {mUpdateMutex};

        Error err;

        {
            LockGuard lock {mMutex};

            err = update();

            UpdateVisibility();
        }

        NotifyListeners();

        return err;
    }

    /**
     * Replaces the list of instances statuses of the specified node.
     *
     * The storage is not changed on error.
     *
     * @param nodeID node ID, empty for the list of unassigned instances.
     * @param statuses node instances statuses.
     * @return Error.
     */
    Error ReplaceStatuses(const String& nodeID, const Array<InstanceStatus>& statuses);

    /**
     * Updates status of the instance that is already in the list of the status node.
     *
     * @param status instance status.
     * @param[out] changed set to true if the stored status has been changed.
     * @return Error.
     */
    Error UpdateStatus(const InstanceStatus& status, bool& changed);

    /**
     * Removes statuses matching the predicate.
     *
     * @param match predicate that selects statuses to remove.
     */
    template <typename P>
    void RemoveStatuses(P match)
    {
        for (const auto& entry : mStatuses) {
            if (entry.mVisible && match(entry.mStatus)) {
                MarkInstanceUpdated(entry.mStatus);
            }
        }

        mStatuses.RemoveIf([this, &match](const StatusEntry& entry) {
            if (!match(entry.mStatus)) {
                return false;
            }

            LogStatusRemoved(entry.mStatus);

            return true;
        });
    }

    /**
     * Returns the list of instances statuses of the specified node.
     *
     * @param nodeID node ID, empty for the list of unassigned instances.
     * @param[out] statuses node instances statuses.
     * @return Error.
     */
    Error GetNodeStatuses(const String& nodeID, Array<InstanceStatus>& statuses) const;

    /**
     * Returns IDs of nodes that have statuses in the storage, except the list of unassigned instances.
     *
     * @param[out] nodeIDs node IDs.
     * @return Error.
     */
    Error GetNodeIDs(Array<StaticString<cIDLen>>& nodeIDs) const;

private:
    static constexpr auto cMaxNumListeners = 8;

    struct StatusEntry {
        explicit StatusEntry(const InstanceStatus& status)
            : mStatus(status)
        {
        }

        InstanceStatus mStatus;
        // The status is visible to other modules.
        bool mVisible {};
        // The status is added or changed, or the visible status of the instance is removed: visibility of the instance
        // statuses should be checked.
        bool mUpdated {};
        // Listeners should be notified about the status.
        bool mNotify {};
    };

    StatusEntry* FindStatus(const InstanceIdent& instance, const String& nodeID);
    void         MarkInstanceUpdated(const InstanceIdent& instance);
    void         UpdateVisibility();
    void         UpdateInstanceVisibility(const InstanceIdent& instance);
    void         NotifyListeners();
    void         LogStatusRemoved(const InstanceStatus& status) const;

    // Serializes updates and listeners notifications, guards listeners. Storage is changed with both locks held.
    Mutex mUpdateMutex;
    // Guards storage.
    mutable Mutex                               mMutex;
    StaticArray<StatusEntry, cMaxNumStatuses>   mStatuses;
    StaticArray<ListenerItf*, cMaxNumListeners> mListeners;
};

} // namespace aos::statushandler

#endif
