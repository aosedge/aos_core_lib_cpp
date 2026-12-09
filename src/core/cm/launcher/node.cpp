/*
 * Copyright (C) 2025 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/common/tools/logger.hpp>

#include "node.hpp"
#include "utils.hpp"

namespace aos::cm::launcher {

auto FilterActiveNodeInstances(const Array<InstanceStatus>& array, const String& nodeID)
{
    auto cmp = [nodeID](const InstanceStatus& status) {
        return status.mNodeID == nodeID && status.mState != aos::InstanceStateEnum::eInactive;
    };

    return Filter(array, cmp);
}

auto FilterByNode(const Array<SharedPtr<Instance>>& array, const String& nodeID)
{
    auto cmp = [nodeID](const SharedPtr<Instance>& instance) { return instance->GetInfo().mNodeID == nodeID; };

    return Filter(array, cmp);
}

/***********************************************************************************************************************
 * Public
 **********************************************************************************************************************/

void Node::Init(AllocatorItf& allocator, const String& id, unitconfig::NodeConfigProviderItf& nodeConfigProvider,
    InstanceRunnerItf& instanceRunner)
{
    mNodeConfigProvider = &nodeConfigProvider;
    mInstanceRunner     = &instanceRunner;
    mAllocator          = &allocator;

    mInfo.mNodeID = id;
    mInfo.mState  = NodeStateEnum::eUnprovisioned;
}

void Node::PrepareForBalancing(bool rebalancing)
{
    UpdateConfig();

    mRuntimeAvailableCPU.Clear();
    mRuntimeAvailableRAM.Clear();
    mMaxInstances.Clear();

    mNeedBalancing = rebalancing && IsUsageAboveMaxThreshold();

    auto totalCPU = mInfo.mMaxDMIPS;
    auto totalRAM = mInfo.mTotalRAM;

    // For nodes requiring rebalancing, we need to decrease resource consumption below the low threshold.
    if (mNeedBalancing && mConfig.mAlertRules.HasValue()) {
        const auto& alertRules = mConfig.mAlertRules.GetValue();
        if (alertRules.mCPU.HasValue()) {
            totalCPU = static_cast<size_t>(
                static_cast<double>(mInfo.mMaxDMIPS) * alertRules.mCPU.GetValue().mMinThreshold / 100.0);
        }

        if (alertRules.mRAM.HasValue()) {
            totalRAM = static_cast<size_t>(
                static_cast<double>(mInfo.mTotalRAM) * alertRules.mRAM.GetValue().mMinThreshold / 100.0);
        }
    }

    mAvailableCPU       = mSystemCPUUsage > totalCPU ? 0 : totalCPU - mSystemCPUUsage;
    mAvailableRAM       = mSystemRAMUsage > totalRAM ? 0 : totalRAM - mSystemRAMUsage;
    mAvailableResources = mInfo.mResources;
    for (auto& resource : mAvailableResources) {
        resource.mSharedCount = resource.mSharedCount == 0 ? SIZE_MAX : resource.mSharedCount;
    }

    if (mNeedBalancing) {
        LOG_DBG() << "Node resource usage" << Log::Field("nodeID", mInfo.mNodeID) << Log::Field("RAM", mSystemRAMUsage)
                  << Log::Field("CPU", mSystemCPUUsage);
    }

    LOG_DBG() << "Available resources" << Log::Field("nodeID", mInfo.mNodeID) << Log::Field("RAM", mAvailableRAM)
              << Log::Field("CPU", mAvailableCPU);
}

void Node::UpdateMonitoringData(const monitoring::NodeMonitoringData& monitoringData)
{
    mTotalCPUUsage = static_cast<size_t>(monitoringData.mMonitoringData.mCPU);
    mTotalRAMUsage = monitoringData.mMonitoringData.mRAM;

    mSystemCPUUsage = GetSystemCPUUsage(monitoringData);
    mSystemRAMUsage = GetSystemRAMUsage(monitoringData);
}

bool Node::UpdateInfo(const UnitNodeInfo& info)
{
    // Skip checking resources and runtimes if connection status is changed.
    if (mInfo.mIsConnected != info.mIsConnected) {
        mInfo.mResources = info.mResources;
        mInfo.mRuntimes  = info.mRuntimes;
    }

    // Skip connection status change.
    mInfo.mIsConnected = info.mIsConnected;

    // Check if node info has changed.
    bool nodeChanged = mInfo != info;
    if (nodeChanged) {
        mInfo = info;
    }

    if (!info.mIsConnected) {
        mIsNodeStatusReceived = false;
    }

    return nodeChanged;
}

size_t Node::GetAvailableCPU() const
{
    return mAvailableCPU;
}

size_t Node::GetAvailableRAM() const
{
    return mAvailableRAM;
}

size_t Node::GetAvailableCPU(const String& runtimeID)
{
    const auto* ptr = GetPtrToAvailableCPU(runtimeID);

    return ptr == nullptr ? 0 : *ptr;
}

size_t Node::GetAvailableRAM(const String& runtimeID)
{
    const auto* ptr = GetPtrToAvailableRAM(runtimeID);

    return ptr == nullptr ? 0 : *ptr;
}

size_t Node::GetAvailableResourceCount(const String& resourceName) const
{
    const auto it
        = mAvailableResources.FindIf([&resourceName](const ResourceInfo& info) { return info.mName == resourceName; });
    if (it == mAvailableResources.end()) {
        return 0;
    }

    return it->mSharedCount;
}

bool Node::IsMaxNumInstancesReached(const String& runtimeID)
{
    const auto* ptr = GetPtrToMaxNumInstances(runtimeID);

    return ptr == nullptr || *ptr == 0;
}

void Node::UpdateConfig()
{
    if (auto err = mNodeConfigProvider->GetNodeConfig(mInfo.mNodeID, mInfo.mNodeType, mConfig); !err.IsNone()) {
        LOG_ERR() << "Get node config failed" << Log::Field("nodeID", mInfo.mNodeID) << Log::Field(AOS_ERROR_WRAP(err));
    }
}

Error Node::ReserveResources(const InstanceIdent& instanceIdent, const String& runtimeID, size_t reqCPU, size_t reqRAM,
    const Array<oci::ResourceInfo>& reqResources)
{
    (void)instanceIdent;

    // Adjust available RAM
    auto availableRAM = GetPtrToAvailableRAM(runtimeID);
    if (availableRAM == nullptr) {
        return AOS_ERROR_WRAP(ErrorEnum::eFailed);
    }

    if (*availableRAM < reqRAM) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    *availableRAM -= reqRAM;
    auto restoreRAM = DeferRelease([&availableRAM, &reqRAM]() { *availableRAM += reqRAM; });

    // Adjust available CPU
    auto availableCPU = GetPtrToAvailableCPU(runtimeID);
    if (availableCPU == nullptr) {
        return AOS_ERROR_WRAP(ErrorEnum::eFailed);
    }

    if (*availableCPU < reqCPU) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    *availableCPU -= reqCPU;
    auto restoreCPU = DeferRelease([&availableCPU, &reqCPU]() { *availableCPU += reqCPU; });

    // Adjust max number of instances
    auto maxNumInstances = GetPtrToMaxNumInstances(runtimeID);
    if (maxNumInstances == nullptr) {
        return AOS_ERROR_WRAP(ErrorEnum::eFailed);
    }

    if (*maxNumInstances == 0) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    (*maxNumInstances)--;
    auto restoreMaxNumInstances = DeferRelease([&maxNumInstances]() { (*maxNumInstances)++; });

    // Adjust shared resources
    auto curIt            = reqResources.begin();
    auto restoreResources = DeferRelease([this, &reqResources, &curIt]() {
        for (auto restoreIt = reqResources.begin(); restoreIt != curIt; ++restoreIt) {
            auto availableResource = mAvailableResources.FindIf(
                [restoreIt](const ResourceInfo& info) { return info.mName == restoreIt->mName; });
            assert(availableResource != mAvailableResources.end());

            availableResource->mSharedCount++;
        }
    });

    for (; curIt != reqResources.end(); ++curIt) {
        auto availableResource
            = mAvailableResources.FindIf([curIt](const ResourceInfo& info) { return info.mName == curIt->mName; });

        if (availableResource == mAvailableResources.end() || availableResource->mSharedCount < 1) {
            return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
        }

        availableResource->mSharedCount--;
    }

    (void)restoreResources.Release();
    (void)restoreMaxNumInstances.Release();
    (void)restoreCPU.Release();
    (void)restoreRAM.Release();

    return ErrorEnum::eNone;
}

Error Node::SendScheduledInstances(
    const Array<SharedPtr<Instance>>& scheduledInstances, Array<InstanceStatus>& statuses)
{
    return RunInstances(scheduledInstances, statuses);
}

RetWithError<bool> Node::ResendInstances(const Array<SharedPtr<Instance>>& activeInstances,
    const Array<InstanceStatus>& runningInstances, bool forceResend, Array<InstanceStatus>& statuses)
{
    size_t runningNodeInstances = 0;
    bool   isChanged            = false;

    for (const auto& status : FilterActiveNodeInstances(runningInstances, mInfo.mNodeID)) {
        runningNodeInstances++;

        auto isActive = activeInstances.ContainsIf([&status](const SharedPtr<Instance>& item) {
            return static_cast<const InstanceIdent&>(status) == item->GetInfo().mInstanceIdent
                && status.mRuntimeID == item->GetInfo().mRuntimeID;
        });

        if (!isActive) {
            isChanged = true;
        }
    }

    size_t activeNodeInstances = 0;

    for (const auto& instance : FilterByNode(activeInstances, mInfo.mNodeID)) {
        (void)instance;

        activeNodeInstances++;
    }

    // Instance list didn't change, skip update.
    if (!forceResend && !isChanged && activeNodeInstances == runningNodeInstances) {
        return {false, ErrorEnum::eNone};
    }

    LOG_INF() << "Resend node instances" << Log::Field("nodeID", mInfo.mNodeID);

    if (auto err = RunInstances(activeInstances, statuses); !err.IsNone()) {
        return {false, err};
    }

    return {true, ErrorEnum::eNone};
}

/***********************************************************************************************************************
 * Private
 **********************************************************************************************************************/

size_t Node::GetSystemCPUUsage(const monitoring::NodeMonitoringData& monitoringData) const
{
    size_t instanceUsage = 0;

    for (const auto& instance : monitoringData.mInstances) {
        instanceUsage += static_cast<size_t>(instance.mMonitoringData.mCPU);
    }

    if (static_cast<double>(instanceUsage) > monitoringData.mMonitoringData.mCPU) {
        return 0;
    }

    return static_cast<size_t>(monitoringData.mMonitoringData.mCPU - static_cast<double>(instanceUsage));
}

size_t Node::GetSystemRAMUsage(const monitoring::NodeMonitoringData& monitoringData) const
{
    size_t instanceUsage = 0;

    for (const auto& instance : monitoringData.mInstances) {
        instanceUsage += instance.mMonitoringData.mRAM;
    }

    if (instanceUsage > monitoringData.mMonitoringData.mRAM) {
        return 0;
    }

    return monitoringData.mMonitoringData.mRAM - instanceUsage;
}

bool Node::IsUsageAboveMaxThreshold() const
{
    if (!mConfig.mAlertRules.HasValue()) {
        return false;
    }

    const auto& alertRules = mConfig.mAlertRules.GetValue();

    if (alertRules.mCPU.HasValue()) {
        const auto usedCPU = mTotalCPUUsage;
        const auto maxTreshold
            = static_cast<double>(mInfo.mMaxDMIPS) * alertRules.mCPU.GetValue().mMaxThreshold / 100.0;

        if (static_cast<double>(usedCPU) > maxTreshold) {
            return true;
        }
    }

    if (alertRules.mRAM.HasValue()) {
        const auto usedRAM = mTotalRAMUsage;
        const auto maxTreshold
            = static_cast<double>(mInfo.mTotalRAM) * alertRules.mRAM.GetValue().mMaxThreshold / 100.0;

        if (static_cast<double>(usedRAM) > maxTreshold) {
            return true;
        }
    }

    return false;
}

size_t* Node::GetPtrToAvailableCPU(const String& runtimeID)
{
    auto runtime = mInfo.mRuntimes.FindIf(
        [&runtimeID](const RuntimeInfo& runtimeInfo) { return runtimeInfo.mRuntimeID == runtimeID; });

    if (runtime == mInfo.mRuntimes.end()) {
        return nullptr;
    }

    if (runtime->mAllowedDMIPS.HasValue()) {
        if (auto err = mRuntimeAvailableCPU.TryEmplace(runtimeID, runtime->mAllowedDMIPS.GetValue()); !err.IsNone()) {
            return nullptr;
        }

        return &mRuntimeAvailableCPU.Find(runtimeID)->mSecond;
    } else {
        return &mAvailableCPU;
    }
}

size_t* Node::GetPtrToAvailableRAM(const String& runtimeID)
{
    auto runtime = mInfo.mRuntimes.FindIf(
        [&runtimeID](const RuntimeInfo& runtimeInfo) { return runtimeInfo.mRuntimeID == runtimeID; });

    if (runtime == mInfo.mRuntimes.end()) {
        return nullptr;
    }

    if (runtime->mAllowedRAM.HasValue()) {
        if (auto err = mRuntimeAvailableRAM.TryEmplace(runtimeID, runtime->mAllowedRAM.GetValue()); !err.IsNone()) {
            return nullptr;
        }

        return &mRuntimeAvailableRAM.Find(runtimeID)->mSecond;
    } else {
        return &mAvailableRAM;
    }
}

size_t* Node::GetPtrToMaxNumInstances(const String& runtimeID)
{
    auto runtime = mInfo.mRuntimes.FindIf(
        [&runtimeID](const RuntimeInfo& runtimeInfo) { return runtimeInfo.mRuntimeID == runtimeID; });

    if (runtime == mInfo.mRuntimes.end()) {
        return nullptr;
    }

    auto maxInstances = runtime->mMaxInstances == 0 ? cMaxNumInstances : runtime->mMaxInstances;
    if (auto err = mMaxInstances.TryEmplace(runtimeID, maxInstances); !err.IsNone()) {
        return nullptr;
    }

    return &mMaxInstances.Find(runtimeID)->mSecond;
}

Error Node::RunInstances(const Array<SharedPtr<Instance>>& instances, Array<InstanceStatus>& statuses)
{
    auto nodeInstances = MakeUnique<StaticArray<aos::InstanceInfo, cMaxNumInstances>>(mAllocator);
    if (!nodeInstances) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    for (const auto& instance : FilterByNode(instances, mInfo.mNodeID)) {
        if (auto err = nodeInstances->PushBack(instance->GetSMInfo()); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    }

    LOG_INF() << "Run node instances" << Log::Field("nodeID", mInfo.mNodeID)
              << Log::Field("instances", nodeInstances->Size());

    for (const auto& instance : *nodeInstances) {
        LOG_INF() << "Run node instance" << Log::Field("instance", static_cast<const InstanceIdent&>(instance))
                  << Log::Field("runtimeID", instance.mRuntimeID);
    }

    statuses.Clear();

    if (auto err = mInstanceRunner->RunInstances(mInfo.mNodeID, *nodeInstances, statuses); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

} // namespace aos::cm::launcher
