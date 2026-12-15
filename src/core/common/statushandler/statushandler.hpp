/*
 * Copyright (C) 2026 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef AOS_CORE_COMMON_STATUSHANDLER_STATUSHANDLER_HPP_
#define AOS_CORE_COMMON_STATUSHANDLER_STATUSHANDLER_HPP_

#include <core/common/config.hpp>
#include <core/common/tools/thread.hpp>

#include "itf/handler.hpp"
#include "itf/provider.hpp"

namespace aos::statushandler {

/**
 * Max number of instance status listeners.
 */
constexpr auto cMaxNumListeners = AOS_CONFIG_STATUSHANDLER_MAX_NUM_LISTENERS;

/**
 * Status handler.
 *
 * Stores instances statuses and notifies listeners about status changes. Listeners are notified outside of the
 * internal lock, so they may call the status handler back.
 */
class StatusHandler : public ProviderItf, public virtual HandlerItf {
public:
    /**
     * Returns statuses of all instances.
     *
     * @param[out] statuses instances statuses.
     * @return Error.
     */
    Error GetAllInstancesStatuses(Array<InstanceStatus>& statuses) override;

    /**
     * Returns statuses of node instances.
     *
     * @param nodeID node identifier.
     * @param[out] statuses instances statuses.
     * @return Error.
     */
    Error GetNodeInstancesStatuses(const String& nodeID, Array<InstanceStatus>& statuses) override;

    /**
     * Subscribes status notifications.
     *
     * @param listener status listener.
     * @return Error.
     */
    Error SubscribeListener(ListenerItf& listener) override;

    /**
     * Unsubscribes status notifications.
     *
     * @param listener status listener.
     * @return Error.
     */
    Error UnsubscribeListener(ListenerItf& listener) override;

    /**
     * Sets status for a single instance.
     *
     * @param status instance status.
     * @return Error.
     */
    Error SetInstanceStatus(const InstanceStatus& status) override;

    /**
     * Sets node instances statuses.
     *
     * Statuses of the node instances that are not present in the provided statuses are removed.
     *
     * @param nodeID node identifier.
     * @param statuses instances statuses.
     * @return Error.
     */
    Error SetNodeInstancesStatuses(const String& nodeID, const Array<InstanceStatus>& statuses) override;

    /**
     * Clears orphan statuses: statuses of instances that are not assigned to any node.
     *
     * @return Error.
     */
    Error ClearOrphanStatuses() override;

protected:
    /**
     * Updates instance status and notifies listeners if the status has changed.
     *
     * @param status instance status.
     * @return RetWithError<bool> true if the status has changed.
     */
    RetWithError<bool> UpdateInstanceStatus(const InstanceStatus& status);

    /**
     * Replaces statuses of the node instances, or of all other nodes instances if otherNodes is set, and notifies
     * listeners about changed statuses.
     *
     * @param nodeID node identifier.
     * @param otherNodes replace statuses of all nodes except the specified one.
     * @param statuses instances statuses.
     * @return Error.
     */
    Error ReplaceStatuses(const String& nodeID, bool otherNodes, const Array<InstanceStatus>& statuses);

private:
    using ListenerArray = StaticArray<ListenerItf*, cMaxNumListeners>;

    RetWithError<bool> StoreStatus(const InstanceStatus& status);
    static void        NotifyListeners(const ListenerArray& listeners, const InstanceStatus& status);

    Mutex               mMutex;
    InstanceStatusArray mStatuses;
    ListenerArray       mListeners;
};

} // namespace aos::statushandler

#endif
