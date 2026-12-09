/*
 * Copyright (C) 2025 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef AOS_CORE_CM_LAUNCHER_NODE_HPP_
#define AOS_CORE_CM_LAUNCHER_NODE_HPP_

#include <core/cm/nodeinfoprovider/itf/nodeinfoprovider.hpp>
#include <core/cm/unitconfig/itf/nodeconfigprovider.hpp>
#include <core/common/monitoring/itf/monitoringdata.hpp>

#include "itf/instancerunner.hpp"

#include "instance.hpp"
#include "nodeitf.hpp"

namespace aos::cm::launcher {

/** @addtogroup cm Communication Manager
 *  @{
 */

/**
 * Auxiliary class to manage node information.
 */
class Node : public NodeItf {
public:
    /**
     * Initializes node.
     *
     * @param allocator allocator.
     * @param info node information.
     * @param nodeConfigProvider node config provider.
     * @param instanceRunner instance runner interface.
     */
    void Init(AllocatorItf& allocator, const String& id, unitconfig::NodeConfigProviderItf& nodeConfigProvider,
        InstanceRunnerItf& instanceRunner);

    /**
     * Prepares node for balancing.
     *
     * @param monitoringData node monitoring data.
     * @param rebalancing flag indicating rebalancing.
     */
    void PrepareForBalancing(bool rebalancing);

    /**
     * Updates node monitoring data.
     *
     * @param monitoringData node monitoring data.
     */
    void UpdateMonitoringData(const monitoring::NodeMonitoringData& monitoringData);

    /**
     * Returns node information.
     *
     * @return const UnitNodeInfo&.
     */
    const UnitNodeInfo& GetInfo() const { return mInfo; }

    /**
     * Updates node information.
     *
     * @param info node information.
     * @return bool.
     */
    bool UpdateInfo(const UnitNodeInfo& info);

    /**
     * Returns available CPU.
     *
     * @return size_t.
     */
    size_t GetAvailableCPU() const;

    /**
     * Returns available RAM.
     *
     * @return size_t.
     */
    size_t GetAvailableRAM() const;

    /**
     * Returns available CPU for runtime.
     *
     * @param runtimeID runtime identifier.
     * @return size_t.
     */
    size_t GetAvailableCPU(const String& runtimeID);

    /**
     * Returns available RAM for runtime.
     *
     * @param runtimeID runtime identifier.
     * @return size_t.
     */
    size_t GetAvailableRAM(const String& runtimeID);

    /**
     * Returns available count of a shared resource by name.
     *
     * @param resourceName resource name.
     * @return size_t available count (0 if the resource is not exposed by the node).
     */
    size_t GetAvailableResourceCount(const String& resourceName) const override;

    /**
     * Reserves runtime resources for instance.
     *
     * @param instanceIdent instance identifier (currently unused).
     * @param runtimeID runtime identifier.
     * @param reqCPU requested CPU.
     * @param reqRAM requested RAM.
     * @param reqResources requested shared resources.
     * @return Error.
     */
    Error ReserveResources(const InstanceIdent& instanceIdent, const String& runtimeID, size_t reqCPU, size_t reqRAM,
        const Array<oci::ResourceInfo>& reqResources) override;

    /**
     * Returns node configuration.
     *
     * @return const NodeConfig&
     */
    const NodeConfig& GetConfig() const override { return mConfig; }

    /**
     * Indicates whether node requires rebalancing.
     *
     * @return bool.
     */
    bool NeedBalancing() const override { return mNeedBalancing; }

    /**
     * Sends scheduled instances to node.
     *
     * @param scheduledInstances scheduled instances.
     * @param[out] statuses initial node instances statuses.
     * @return Error.
     */
    Error SendScheduledInstances(const Array<SharedPtr<Instance>>& scheduledInstances, Array<InstanceStatus>& statuses);

    /**
     * Resends instances to node if the node instances differ from the active ones.
     *
     * @param activeInstances active instances.
     * @param runningInstances running instances.
     * @param forceResend resend instances even if they don't differ.
     * @param[out] statuses initial node instances statuses.
     * @return RetWithError<bool> true if instances are sent.
     */
    RetWithError<bool> ResendInstances(const Array<SharedPtr<Instance>>& activeInstances,
        const Array<InstanceStatus>& runningInstances, bool forceResend, Array<InstanceStatus>& statuses);

    /**
     * Checks whether max number of instances is reached.
     *
     * @param runtimeID runtime identifier.
     * @return bool.
     */
    bool IsMaxNumInstancesReached(const String& runtimeID);

    /**
     * Updates node config.
     */
    void UpdateConfig();

    /**
     * Indicates whether node is connected.
     *
     * @return bool.
     */
    bool IsConnected() const { return mInfo.mIsConnected && mIsNodeStatusReceived; }

    /**
     * Notifies the node that its instance status has been received.
     */
    void NotifyInstanceStatusReceived() { mIsNodeStatusReceived = true; }

private:
    // Returns CPU usage without Aos service instances.
    size_t GetSystemCPUUsage(const monitoring::NodeMonitoringData& monitoringData) const;
    // Returns CPU usage without Aos service instances.
    size_t GetSystemRAMUsage(const monitoring::NodeMonitoringData& monitoringData) const;
    bool   IsUsageAboveMaxThreshold() const;

    size_t* GetPtrToAvailableCPU(const String& runtimeID);
    size_t* GetPtrToAvailableRAM(const String& runtimeID);
    size_t* GetPtrToMaxNumInstances(const String& runtimeID);

    Error RunInstances(const Array<SharedPtr<Instance>>& instances, Array<InstanceStatus>& statuses);

    unitconfig::NodeConfigProviderItf* mNodeConfigProvider {};
    InstanceRunnerItf*                 mInstanceRunner {};

    UnitNodeInfo mInfo {};
    NodeConfig   mConfig {};
    bool         mNeedBalancing {};
    bool         mIsNodeStatusReceived {};

    size_t mTotalCPUUsage {};
    size_t mTotalRAMUsage {};
    size_t mSystemCPUUsage {};
    size_t mSystemRAMUsage {};

    size_t                                          mAvailableCPU {};
    size_t                                          mAvailableRAM {};
    StaticArray<ResourceInfo, cMaxNumNodeResources> mAvailableResources;

    StaticMap<StaticString<cIDLen>, size_t, cMaxNumNodeRuntimes>            mRuntimeAvailableRAM;
    StaticMap<StaticString<cIDLen>, size_t, cMaxNumNodeRuntimes>            mRuntimeAvailableCPU;
    StaticMap<StaticString<cResourceNameLen>, size_t, cMaxNumNodeResources> mMaxInstances;

    AllocatorItf* mAllocator {};
};

/** @}*/
} // namespace aos::cm::launcher

#endif
