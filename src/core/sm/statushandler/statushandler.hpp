/*
 * Copyright (C) 2026 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef AOS_CORE_SM_STATUSHANDLER_STATUSHANDLER_HPP_
#define AOS_CORE_SM_STATUSHANDLER_STATUSHANDLER_HPP_

#include <core/common/iamclient/itf/currentnodeinfoprovider.hpp>
#include <core/common/statushandler/statushandler.hpp>
#include <core/common/tools/memory.hpp>

#include <core/sm/smclient/itf/connection.hpp>

#include "itf/sender.hpp"

namespace aos::sm::statushandler {

/** @addtogroup sm Service Manager
 *  @{
 */

/**
 * SM instance status handler.
 *
 * Keeps the instances statuses of the whole unit: statuses of the current node are set by the launcher, statuses of
 * other nodes and of unassigned instances are received from CM. Only the changes of the current node are sent to CM.
 */
class StatusHandler : public aos::statushandler::StatusHandler, private smclient::ConnectListenerItf {
public:
    /**
     * Initializes status handler.
     *
     * @param allocator allocator for temporary objects: it should fit one NodeInfo or one InstanceStatusArray.
     * @param currentNodeInfoProvider current node info provider.
     * @param connection CM connection.
     * @param sender instance status sender.
     * @return Error.
     */
    Error Init(AllocatorItf& allocator, const iamclient::CurrentNodeInfoProviderItf& currentNodeInfoProvider,
        smclient::ConnectionItf& connection, SenderItf& sender);

    /**
     * Starts status handler: subscribes to CM connection.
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
     * Replaces the list of instances statuses of the specified node and sends it to CM if it is the current node.
     *
     * The list is sent even if it is not changed. Sending errors are logged and not returned.
     *
     * @param nodeID node ID, empty for the list of unassigned instances.
     * @param statuses node instances statuses.
     * @return Error.
     */
    Error SetNodeInstancesStatuses(const String& nodeID, const Array<InstanceStatus>& statuses) override;

    /**
     * Updates instance status and sends it to CM if it is changed and belongs to the current node.
     *
     * Sending errors are logged and not returned.
     *
     * @param status instance status.
     * @return Error.
     */
    Error SetInstanceStatus(const InstanceStatus& status) override;

private:
    void OnConnect() override;

    AllocatorItf*            mAllocator {};
    smclient::ConnectionItf* mConnection {};
    SenderItf*               mSender {};
    StaticString<cIDLen>     mNodeID;

    // Guarded by the storage lock: changed and read from storage updates only.
    bool mConnected {};
};

/** @}*/

} // namespace aos::sm::statushandler

#endif
