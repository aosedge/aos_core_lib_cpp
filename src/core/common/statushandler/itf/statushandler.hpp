/*
 * Copyright (C) 2026 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef AOS_CORE_COMMON_STATUSHANDLER_ITF_STATUSHANDLER_HPP_
#define AOS_CORE_COMMON_STATUSHANDLER_ITF_STATUSHANDLER_HPP_

#include <core/common/types/instance.hpp>

namespace aos::statushandler {

/**
 * Instance status listener interface.
 */
class ListenerItf {
public:
    /**
     * Destructor.
     */
    virtual ~ListenerItf() = default;

    /**
     * Notifies about visible instance status change.
     *
     * Called without the storage lock, so the listener may get statuses. The listener must not set statuses,
     * subscribe or unsubscribe listeners: it should only remember the change and process it in its own thread.
     *
     * @param status instance status.
     */
    virtual void OnInstanceStatusChanged(const InstanceStatus& status) = 0;
};

/**
 * Instance status provider interface.
 */
class ProviderItf {
public:
    /**
     * Destructor.
     */
    virtual ~ProviderItf() = default;

    /**
     * Returns visible statuses of all instances of the unit: one status per instance.
     *
     * @param[out] statuses instances statuses.
     * @return Error.
     */
    virtual Error GetAllInstancesStatuses(Array<InstanceStatus>& statuses) const = 0;

    /**
     * Subscribes instance status listener.
     *
     * @param listener instance status listener.
     * @return Error.
     */
    virtual Error SubscribeListener(ListenerItf& listener) = 0;

    /**
     * Unsubscribes instance status listener.
     *
     * @param listener instance status listener.
     * @return Error.
     */
    virtual Error UnsubscribeListener(ListenerItf& listener) = 0;
};

/**
 * Instance status handler interface.
 */
class HandlerItf {
public:
    /**
     * Destructor.
     */
    virtual ~HandlerItf() = default;

    /**
     * Replaces the list of instances statuses of the specified node.
     *
     * Statuses of the node that are not present in the list are removed. Empty node ID means the list of unassigned
     * instances. All statuses should have the specified node ID.
     *
     * @param nodeID node ID.
     * @param statuses node instances statuses.
     * @return Error.
     */
    virtual Error SetNodeInstancesStatuses(const String& nodeID, const Array<InstanceStatus>& statuses) = 0;

    /**
     * Updates status of the instance that is already in the list of the status node.
     *
     * The status of an instance that is not in the list of its node is ignored.
     *
     * @param status instance status.
     * @return Error.
     */
    virtual Error SetInstanceStatus(const InstanceStatus& status) = 0;
};

} // namespace aos::statushandler

#endif
