/*
 * Copyright (C) 2026 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef AOS_CORE_CM_STATUSHANDLER_ITF_SENDER_HPP_
#define AOS_CORE_CM_STATUSHANDLER_ITF_SENDER_HPP_

#include <core/common/types/instance.hpp>

namespace aos::cm::statushandler {

/** @addtogroup cm Communication Manager
 *  @{
 */

/**
 * Instance status sender interface.
 *
 * Methods put the message into the queue of the target node and never block.
 */
class SenderItf {
public:
    /**
     * Destructor.
     */
    virtual ~SenderItf() = default;

    /**
     * Sends individual instance status to the specified node.
     *
     * @param targetNodeID node the status is sent to.
     * @param status instance status.
     * @return Error.
     */
    virtual Error SendInstanceStatus(const String& targetNodeID, const InstanceStatus& status) = 0;

    /**
     * Sends the list of instances statuses of a node to the specified node.
     *
     * @param targetNodeID node the statuses are sent to.
     * @param nodeID node the statuses belong to, empty for the list of unassigned instances.
     * @param statuses instances statuses.
     * @return Error.
     */
    virtual Error SendNodeInstancesStatuses(
        const String& targetNodeID, const String& nodeID, const Array<InstanceStatus>& statuses)
        = 0;
};

/** @}*/

} // namespace aos::cm::statushandler

#endif
