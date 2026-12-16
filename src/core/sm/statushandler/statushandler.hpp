/*
 * Copyright (C) 2026 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef AOS_CORE_SM_STATUSHANDLER_STATUSHANDLER_HPP_
#define AOS_CORE_SM_STATUSHANDLER_STATUSHANDLER_HPP_

#include <core/common/statushandler/statushandler.hpp>
#include <core/common/tools/memory.hpp>

#include "itf/handler.hpp"
#include "itf/sender.hpp"

namespace aos::sm::statushandler {

/** @addtogroup sm Service Manager
 *  @{
 */

/**
 * SM status handler.
 *
 * Stores statuses of local and other nodes instances. Changes of local instances statuses are sent to CM. A status
 * without node ID is a local instance status: the local node ID is set to it.
 */
class StatusHandler : public aos::statushandler::StatusHandler, public HandlerItf {
public:
    /**
     * Initializes status handler.
     *
     * @param allocator allocator.
     * @param nodeID local node identifier.
     * @param sender instance status sender.
     * @return Error.
     */
    Error Init(AllocatorItf& allocator, const String& nodeID, SenderItf& sender);

    /**
     * Sets status for a single instance. Changed local instance status is sent to CM.
     *
     * @param status instance status.
     * @return Error.
     */
    Error SetInstanceStatus(const InstanceStatus& status) override;

    /**
     * Sets local node instances statuses and sends them to CM.
     *
     * @param nodeID local node identifier, empty node identifier means the local node.
     * @param statuses instances statuses.
     * @return Error.
     */
    Error SetNodeInstancesStatuses(const String& nodeID, const Array<InstanceStatus>& statuses) override;

    /**
     * Sets instances statuses of other nodes.
     *
     * @param statuses instances statuses.
     * @return Error.
     */
    Error SetOtherNodesInstancesStatuses(const Array<InstanceStatus>& statuses) override;

    /**
     * Sets status of other node instance received from CM. A status without node ID is a status of an instance not
     * assigned to any node.
     *
     * @param status instance status.
     * @return Error.
     */
    Error SetOtherNodeInstanceStatus(const InstanceStatus& status) override;

private:
    Error SetStatus(const InstanceStatus& status);

    AllocatorItf*        mAllocator {};
    StaticString<cIDLen> mNodeID;
    SenderItf*           mSender {};
};

/** @}*/

} // namespace aos::sm::statushandler

#endif
