/*
 * Copyright (C) 2026 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef AOS_CORE_CM_STATUSHANDLER_STATUSHANDLER_HPP_
#define AOS_CORE_CM_STATUSHANDLER_STATUSHANDLER_HPP_

#include <core/common/statushandler/statushandler.hpp>
#include <core/common/tools/memory.hpp>

#include <core/cm/nodeinfoprovider/itf/nodeinfoprovider.hpp>

#include "itf/sender.hpp"
#include "itf/statushandler.hpp"

namespace aos::cm::statushandler {

/** @addtogroup cm Communication Manager
 *  @{
 */

/**
 * CM instance status handler.
 *
 * Keeps the instances statuses of the whole unit and sends each change to all active nodes except the node it came
 * from.
 */
class StatusHandler : public aos::statushandler::StatusHandler,
                      public HandlerItf,
                      private nodeinfoprovider::NodeInfoListenerItf {
public:
    /**
     * Initializes status handler.
     *
     * @param allocator allocator for temporary objects: it should fit one InstanceStatusArray.
     * @param nodeInfoProvider node info provider.
     * @param sender instance status sender.
     * @return Error.
     */
    Error Init(AllocatorItf& allocator, nodeinfoprovider::NodeInfoProviderItf& nodeInfoProvider, SenderItf& sender);

    /**
     * Starts status handler: subscribes to node info changes.
     *
     * Should be started before SM controller accepts connections, so no node is active at this moment.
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
     * Replaces the list of instances statuses of the specified node and sends it to all other active nodes.
     *
     * The list is sent even if it is not changed. Sending errors are logged and not returned.
     *
     * @param nodeID node ID, empty for the list of unassigned instances.
     * @param statuses node instances statuses.
     * @return Error.
     */
    Error SetNodeInstancesStatuses(const String& nodeID, const Array<InstanceStatus>& statuses) override;

    /**
     * Updates instance status and sends it to all active nodes except the status node if it is changed.
     *
     * Sending errors are logged and not returned.
     *
     * @param status instance status.
     * @return Error.
     */
    Error SetInstanceStatus(const InstanceStatus& status) override;

    /**
     * Replaces the list of unassigned instances statuses and sends it to all active nodes.
     *
     * @param statuses unassigned instances statuses.
     * @return Error.
     */
    Error SetUnassignedInstancesStatuses(const Array<InstanceStatus>& statuses) override;

private:
    void  OnNodeInfoChanged(const UnitNodeInfo& info) override;
    void  BroadcastNodeStatuses(const String& nodeID, const Array<InstanceStatus>& statuses);
    Error SendAllStatuses(const String& targetNodeID);

    AllocatorItf*                          mAllocator {};
    nodeinfoprovider::NodeInfoProviderItf* mNodeInfoProvider {};
    SenderItf*                             mSender {};

    // Guarded by the storage lock: changed and read from storage updates only.
    StaticArray<StaticString<cIDLen>, cMaxNumNodes> mActiveNodes;
};

/** @}*/

} // namespace aos::cm::statushandler

#endif
