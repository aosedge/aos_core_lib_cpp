/*
 * Copyright (C) 2025 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef AOS_CORE_CM_LAUNCHER_NODEMANAGER_HPP_
#define AOS_CORE_CM_LAUNCHER_NODEMANAGER_HPP_

#include <core/cm/nodeinfoprovider/itf/nodeinfoprovider.hpp>
#include <core/cm/storagestate/storagestate.hpp>
#include <core/common/tools/memory.hpp>
#include <core/common/tools/thread.hpp>

#include "instancemanager.hpp"
#include "node.hpp"
#include "overrideenvvarsprocessor.hpp"

namespace aos::cm::launcher {

/** @addtogroup cm Communication Manager
 *  @{
 */

/**
 * Auxiliary to communicate with nodes on the unit.
 */
class NodeManager {
public:
    /**
     * Initializes node manager.
     *
     * @param allocator allocator to use for temporary objects.
     * @param nodeInfoProvider node info provider.
     * @param nodeConfigProvider node config provider.
     * @param runner instance runner interface.
     * @param overrideEnvVarsProcessor override env vars processor.
     */
    void Init(AllocatorItf& allocator, nodeinfoprovider::NodeInfoProviderItf& nodeInfoProvider,
        unitconfig::NodeConfigProviderItf& nodeConfigProvider, InstanceRunnerItf& runner,
        OverrideEnvVarsProcessor& overrideEnvVarsProcessor);

    /**
     * Starts node manager.
     *
     * @return Error.
     */
    Error Start();

    /**
     * Stops node manager.
     *
     * @return Error.
     */
    Error Stop();

    /**
     * Prepares node manager for balancing.
     *
     * @return Error.
     */
    Error PrepareForBalancing(bool rebalancing);

    /**
     * Loads SM data for active instances that were loaded from storage.
     *
     * When instances are created and scheduled normally, the SM data (aos::InstanceInfo) is populated
     * during the Schedule() step. This includes network parameters, storage paths, monitoring params,
     * and other information required by the Service Manager to manage the instance.
     *
     * However, when the system starts and loads active instances from persistent storage, these
     * instances bypass the normal scheduling flow. As a result, their SM data is not automatically
     * populated, even though the instances are already running on their respective nodes.
     *
     * @param activeInstances list of active instances.
     * @param imageInfoProvider image info provider.
     * @return Error.
     */
    Error LoadSMDataForActiveInstances(
        const Array<SharedPtr<Instance>>& activeInstances, ImageInfoProvider& imageInfoProvider);

    /**
     * Notifies that node status has been received.
     *
     * @param nodeID node identifier.
     * @return Error.
     */
    Error NotifyNodeStatusReceived(const String& nodeID);

    /**
     * Updates node info.
     *
     * @param info node information.
     * @return bool.
     */
    bool UpdateNodeInfo(const UnitNodeInfo& info);

    /**
     * Returns connected nodes ordered by priorities.
     *
     * @param nodes output array of nodes.
     * @return Error.
     */
    Error GetConnectedNodes(Array<Node*>& nodes);

    /**
     * Finds node by identifier.
     *
     * @param nodeID node identifier.
     * @return Node*.
     */
    Node* FindNode(const String& nodeID);

    /**
     * Returns nodes.
     *
     * @return Array<Node>&.
     */
    Array<Node>& GetNodes();

    /**
     * Sends scheduled instances to nodes and waits for instance statuses from them.
     *
     * @param lock mutex lock.
     * @param scheduledInstances scheduled instances.
     * @return Error.
     */
    Error SendScheduledInstances(UniqueLock<Mutex>& lock, const Array<SharedPtr<Instance>>& scheduledInstances);

    /**
     * Resends instances to nodes and waits for instance statuses from them.
     *
     * @param lock mutex lock.
     * @param updatedNodes updated nodes.
     * @param activeInstances active instances.
     * @param instanceManager instance manager.
     * @param forceResend resend instances even if they don't differ.
     * @return Error.
     */
    Error ResendInstances(UniqueLock<Mutex>& lock, const Array<StaticString<cIDLen>>& updatedNodes,
        const Array<SharedPtr<Instance>>& activeInstances, InstanceManager& instanceManager, bool forceResend = false);

private:
    static constexpr auto cStatusUpdateTimeout = Time::cMinutes * 10;

    Error FindImageDescriptor(const String& indexDigest, const String& manifestDigest,
        ImageInfoProvider& imageInfoProvider, oci::IndexContentDescriptor& imageDescriptor);

    Error ApplyOverrideEnvVars(const Array<SharedPtr<Instance>>& instances);

    nodeinfoprovider::NodeInfoProviderItf* mNodeInfoProvider {};
    unitconfig::NodeConfigProviderItf*     mNodeConfigProvider {};
    InstanceRunnerItf*                     mRunner {};
    OverrideEnvVarsProcessor*              mOverrideEnvVarsProcessor {};

    AllocatorItf* mAllocator {};

    StaticArray<Node, cMaxNumNodes> mNodes;

    // On each run request, the node sends its new statuses before the response and its final statuses when the
    // launch is finished. The launch is finished on the node when both are received.
    static constexpr auto cNumStatusesPerRun = 2;

    Error ExpectNodeStatuses(const String& nodeID);

    StaticArray<StaticString<cIDLen>, cMaxNumNodes * cNumStatusesPerRun> mNodesExpectedToSendStatus;
    ConditionalVariable                                                  mStatusUpdateCondVar;
};

/** @}*/

} // namespace aos::cm::launcher

#endif
