/*
 * Copyright (C) 2026 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef AOS_CORE_CM_STATUSHANDLER_STATUSHANDLER_HPP_
#define AOS_CORE_CM_STATUSHANDLER_STATUSHANDLER_HPP_

#include <core/cm/nodeinfoprovider/itf/nodeinfoprovider.hpp>
#include <core/common/statushandler/statushandler.hpp>
#include <core/common/tools/memory.hpp>

#include "itf/sender.hpp"

namespace aos::cm::statushandler {

/** @addtogroup cm Communication Manager
 *  @{
 */

/**
 * CM status handler.
 *
 * Stores instances statuses of all nodes and distributes status changes to connected nodes. A newly connected node
 * receives statuses of all other nodes.
 */
class StatusHandler : public aos::statushandler::StatusHandler, private nodeinfoprovider::NodeInfoListenerItf {
public:
    /**
     * Initializes status handler.
     *
     * @param allocator allocator.
     * @param sender instance status sender.
     * @param nodeInfoProvider node info provider.
     * @return Error.
     */
    Error Init(AllocatorItf& allocator, SenderItf& sender, nodeinfoprovider::NodeInfoProviderItf& nodeInfoProvider);

    /**
     * Starts status handler.
     *
     * @return Error.
     */
    Error Start();

    /**
     * Stops status handler.
     *
     * @return Error.
     */
    Error Stop();

    /**
     * Sets status for a single instance. Changed status is sent to all connected nodes except the instance node.
     *
     * @param status instance status.
     * @return Error.
     */
    Error SetInstanceStatus(const InstanceStatus& status) override;

    /**
     * Sets node instances statuses. All other connected nodes receive the updated snapshot of their other nodes
     * instances statuses.
     *
     * @param nodeID node identifier.
     * @param statuses instances statuses.
     * @return Error.
     */
    Error SetNodeInstancesStatuses(const String& nodeID, const Array<InstanceStatus>& statuses) override;

private:
    using NodeIDArray = StaticArray<StaticString<cIDLen>, cMaxNumNodes>;

    void        OnNodeInfoChanged(const UnitNodeInfo& info) override;
    NodeIDArray GetConnectedNodes(const String& exceptNodeID);
    Error       SendOtherNodesInstancesStatuses(const String& nodeID);

    AllocatorItf*                          mAllocator {};
    SenderItf*                             mSender {};
    nodeinfoprovider::NodeInfoProviderItf* mNodeInfoProvider {};

    // Statuses are stored and sent under one lock, so a node gets them in the order they are stored.
    Mutex       mSendMutex;
    Mutex       mNodesMutex;
    NodeIDArray mConnectedNodes;
};

/** @}*/

} // namespace aos::cm::statushandler

#endif
