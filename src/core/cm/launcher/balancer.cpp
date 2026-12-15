/*
 * Copyright (C) 2025 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/common/tools/logger.hpp>

#include "balancer.hpp"

namespace aos::cm::launcher {

/***********************************************************************************************************************
 * Public
 **********************************************************************************************************************/

void Balancer::Init(AllocatorItf& allocator, InstanceManager& instanceManager, ImageInfoProvider& imageInfoProvider,
    NodeManager& nodeManager, MonitoringProviderItf& monitorProvider, InstanceRunnerItf& runner)
{
    mAllocator         = &allocator;
    mInstanceManager   = &instanceManager;
    mImageInfoProvider = &imageInfoProvider;
    mNodeManager       = &nodeManager;
    mMonitorProvider   = &monitorProvider;
    mRunner            = &runner;

    mDependencyChecker.Init(allocator, instanceManager, imageInfoProvider);
}

Error Balancer::RunInstances(UniqueLock<Mutex>& lock, Array<SharedPtr<Instance>>& instances, bool rebalancing)
{
    if (auto err = PrepareForBalancing(rebalancing); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    // Instances with failed dependencies are scheduled with error and skipped by the balancing below.
    if (auto err = mDependencyChecker.CheckDependencies(instances); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (rebalancing) {
        if (auto err = PerformPolicyBalancing(instances); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    }

    if (auto err = PerformNodeBalancing(instances); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    // Submit scheduled instances before sending them to nodes.
    // So status updates expecting by SendScheduledInstances will be assigned to active instances.
    if (auto err = mInstanceManager->SubmitScheduledInstances(); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto err
        = mNodeManager->SendScheduledInstances(lock, mInstanceManager->GetActiveInstances(), *mInstanceManager);
        !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error Balancer::LoadSMDataForActiveInstances()
{
    if (auto err = PrepareForBalancing(false, true); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto loadErr
        = mNodeManager->LoadSMDataForActiveInstances(mInstanceManager->GetActiveInstances(), *mImageInfoProvider);
        !loadErr.IsNone()) {
        return AOS_ERROR_WRAP(loadErr);
    }

    return ErrorEnum::eNone;
}

/***********************************************************************************************************************
 * Private
 **********************************************************************************************************************/

Error Balancer::PerformNodeBalancing(Array<SharedPtr<Instance>>& instances)
{
    LOG_DBG() << "Perform node balancing" << Log::Field("numNodes", mNodeManager->GetNodes().Size())
              << Log::Field("numInstances", instances.Size());

    for (auto& instance : instances) {
        const auto& info = instance->GetInfo();
        const auto& id   = info.mInstanceIdent;

        LOG_DBG() << "Perform node balancing" << Log::Field("instance", id);

        if (mInstanceManager->IsScheduled(id)) {
            LOG_DBG() << "Instance aready scheduled" << Log::Field("instance", id);

            continue;
        }

        auto imageIndex = MakeUnique<oci::ImageIndex>(mAllocator);
        if (!imageIndex) {
            LOG_ERR() << "Can't allocate image index" << Log::Field("instance", id) << Log::Field(ErrorEnum::eNoMemory);

            mInstanceManager->ScheduleInstance(instance, AOS_ERROR_WRAP(ErrorEnum::eNoMemory));

            continue;
        }

        if (auto err = mImageInfoProvider->GetImageIndex(info.mIndexDigest, *imageIndex); !err.IsNone()) {
            LOG_ERR() << "Can't get images" << Log::Field("instance", id)
                      << Log::Field("indexDigest", info.mIndexDigest) << Log::Field(err);

            mInstanceManager->ScheduleInstance(instance, AOS_ERROR_WRAP(err));

            continue;
        }

        Error scheduleErr = ErrorEnum::eNotFound;

        for (const auto& manifest : imageIndex->mManifests) {
            LOG_DBG() << "Try to schedule instance" << Log::Field("instance", id)
                      << Log::Field("manifest", manifest.mDigest);

            scheduleErr = ScheduleInstance(instance, manifest);
            if (scheduleErr.IsNone()) {
                LOG_DBG() << "Instance scheduled successfully" << Log::Field("nodeID", info.mNodeID);

                break;
            }
        }

        if (!scheduleErr.IsNone()) {
            LOG_ERR() << "Can't schedule instance" << Log::Field(scheduleErr);

            mInstanceManager->ScheduleInstance(instance, scheduleErr);
        }
    }

    return ErrorEnum::eNone;
}

Error Balancer::ScheduleInstance(SharedPtr<Instance>& instance, const oci::IndexContentDescriptor& imageDescriptor)
{
    auto nodes = MakeUnique<StaticArray<Node*, cMaxNumNodes>>(mAllocator);
    if (!nodes) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    auto releaseConfigs = DeferRelease([&instance]() { instance->ResetConfigs(); });

    if (auto err = instance->LoadConfigs(imageDescriptor); !err.IsNone()) {
        return AOS_ERROR_WRAP(Error(err, "can't load instance configs"));
    }

    // Select node runtimes
    if (auto err = mNodeManager->GetConnectedNodes(*nodes); !err.IsNone()) {
        return AOS_ERROR_WRAP(Error(err, "get connected nodes failed"));
    }

    if (auto err = SelectNodes(*instance, *nodes); !err.IsNone()) {
        return AOS_ERROR_WRAP(Error(err, "can't find node for instance"));
    }

    auto [nodeRuntime, selectErr] = SelectRuntime(*instance, *nodes);
    if (!selectErr.IsNone()) {
        return AOS_ERROR_WRAP(Error(selectErr, "can't find runtime for instance"));
    }

    // Schedule instance
    const auto& node    = nodeRuntime.mFirst;
    const auto& runtime = nodeRuntime.mSecond;

    if (auto err = mInstanceManager->ScheduleInstance(instance, *node, // NOSONAR cpp:S2259 - non-null on success
            runtime->mRuntimeID);
        !err.IsNone()) {
        return AOS_ERROR_WRAP(Error(err, "can't schedule instance"));
    }

    return ErrorEnum::eNone;
}

Error Balancer::SelectNodes(Instance& instance, Array<Node*>& nodes) const
{
    FilterNodesByID(instance, nodes);
    if (nodes.IsEmpty()) {
        return AOS_ERROR_WRAP(Error(ErrorEnum::eNotFound, "no nodes with given ID"));
    }

    FilterNodesByLabels(instance, nodes);
    if (nodes.IsEmpty()) {
        return AOS_ERROR_WRAP(Error(ErrorEnum::eNotFound, "no nodes with instance labels"));
    }

    FilterNodesByResources(instance, nodes);
    if (nodes.IsEmpty()) {
        return AOS_ERROR_WRAP(Error(ErrorEnum::eNotFound, "no nodes with service resources"));
    }

    return ErrorEnum::eNone;
}

void Balancer::FilterNodesByID(const Instance& instance, Array<Node*>& nodes) const
{
    (void)nodes.RemoveIf([&instance](const Node* node) { return !instance.IsNodeIDOk(node->GetInfo().mNodeID); });
}

void Balancer::FilterNodesByLabels(const Instance& instance, Array<Node*>& nodes) const
{
    (void)nodes.RemoveIf(
        [&instance](const Node* node) { return !instance.AreNodeLabelsOk(node->GetConfig().mLabels); });
}

void Balancer::FilterNodesByResources(Instance& instance, Array<Node*>& nodes) const
{
    (void)nodes.RemoveIf([&instance](const Node* node) { return !instance.AreNodeResourcesOk(*node); });
}

RetWithError<Pair<Node*, const RuntimeInfo*>> Balancer::SelectRuntime(Instance& instance, const Array<Node*>& nodes)
{
    auto nodeRuntimes = MakeUnique<NodeRuntimes>(mAllocator);
    if (!nodeRuntimes) {
        return {nullptr, AOS_ERROR_WRAP(ErrorEnum::eNoMemory)};
    }

    if (auto err = CreateRuntimes(nodes, *nodeRuntimes); !err.IsNone()) {
        return {nullptr, AOS_ERROR_WRAP(err)};
    }

    FilterByRuntimeType(instance, *nodeRuntimes);
    if (nodeRuntimes->IsEmpty()) {
        return {nullptr, AOS_ERROR_WRAP(Error(ErrorEnum::eNotFound, "no runtimes with requested runtime type"))};
    }

    FilterByPlatform(instance, *nodeRuntimes);
    if (nodeRuntimes->IsEmpty()) {
        return {nullptr, AOS_ERROR_WRAP(Error(ErrorEnum::eNotFound, "no runtimes with requested platform"))};
    }

    FilterByCPU(instance, *nodeRuntimes);
    if (nodeRuntimes->IsEmpty()) {
        return {nullptr, AOS_ERROR_WRAP(Error(ErrorEnum::eNotFound, "no runtimes with requested CPU"))};
    }

    FilterByRAM(instance, *nodeRuntimes);
    if (nodeRuntimes->IsEmpty()) {
        return {nullptr, AOS_ERROR_WRAP(Error(ErrorEnum::eNotFound, "no runtimes with requested RAM"))};
    }

    FilterByNumInstances(*nodeRuntimes);
    if (nodeRuntimes->IsEmpty()) {
        return {nullptr, AOS_ERROR_WRAP(Error(ErrorEnum::eNotFound, "no runtimes with available instance slots"))};
    }

    FilterTopPriorityNodes(*nodeRuntimes);
    if (nodeRuntimes->IsEmpty()) {
        return {nullptr, AOS_ERROR_WRAP(Error(ErrorEnum::eNotFound, "no runtimes after top priority filtering"))};
    }

    // Select best node.
    using NodeRuntimesItem = NodeRuntimes::ValueType;

    auto nodeCmp = [](const NodeRuntimesItem& left, const NodeRuntimesItem& right) {
        if (left.mFirst->GetConfig().mPriority != right.mFirst->GetConfig().mPriority) {
            return left.mFirst->GetConfig().mPriority > right.mFirst->GetConfig().mPriority;
        }

        if (left.mFirst->GetAvailableCPU() != right.mFirst->GetAvailableCPU()) {
            return left.mFirst->GetAvailableCPU() > right.mFirst->GetAvailableCPU();
        }

        if (left.mFirst->GetAvailableRAM() != right.mFirst->GetAvailableRAM()) {
            return left.mFirst->GetAvailableRAM() > right.mFirst->GetAvailableRAM();
        }

        return left.mFirst->GetConfig().mNodeID < right.mFirst->GetConfig().mNodeID;
    };

    auto& bestNode = *nodeRuntimes->Min(nodeCmp);

    // Select best runtime.
    auto& bestNodeRuntimes = bestNode.mSecond;

    bestNodeRuntimes.Sort(
        [](const RuntimeInfo* left, const RuntimeInfo* right) { return left->mRuntimeType < right->mRuntimeType; });

    // Return result.
    Pair<Node*, const RuntimeInfo*> result {bestNode.mFirst, bestNodeRuntimes.Front()};

    return {result, ErrorEnum::eNone};
}

Error Balancer::CreateRuntimes(const Array<Node*>& nodes, NodeRuntimes& runtimes) const
{
    for (auto node : nodes) {
        if (auto err = runtimes.Emplace(node); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }

        auto& nodeRuntimes = runtimes.Find(node)->mSecond;

        for (const auto& nodeRuntime : node->GetInfo().mRuntimes) {
            if (auto err = nodeRuntimes.PushBack(&nodeRuntime); !err.IsNone()) {
                return AOS_ERROR_WRAP(err);
            }
        }

        // Remove node with no runtimes
        if (nodeRuntimes.IsEmpty()) {
            (void)runtimes.Remove(node);
        }
    }

    return ErrorEnum::eNone;
}

template <typename Filter>
void Balancer::FilterRuntimes(NodeRuntimes& runtimes, Filter& filter) const
{
    for (auto it = runtimes.begin(); it != runtimes.end();) {
        auto& node         = it->mFirst;
        auto& nodeRuntimes = it->mSecond;

        for (auto runtimeIt = nodeRuntimes.begin(); runtimeIt != nodeRuntimes.end();) {
            if (!filter(node, *runtimeIt)) {
                runtimeIt = nodeRuntimes.Erase(runtimeIt);
            } else {
                runtimeIt++;
            }
        }

        if (nodeRuntimes.IsEmpty()) {
            it = runtimes.Erase(it);
        } else {
            it++;
        }
    }
}

void Balancer::FilterByRuntimeType(const Instance& instance, NodeRuntimes& runtimes) const
{
    auto filter = [&instance](const Node* node, const RuntimeInfo* runtime) {
        (void)node;

        return instance.IsRuntimeTypeOk(runtime->mRuntimeType, runtime->mRuntimeID);
    };

    FilterRuntimes(runtimes, filter);
}

void Balancer::FilterByPlatform(const Instance& instance, NodeRuntimes& runtimes) const
{
    auto filter = [&instance](const Node* node, const RuntimeInfo* runtime) {
        (void)node;

        return instance.IsPlatformOk(*runtime);
    };

    FilterRuntimes(runtimes, filter);
}

void Balancer::FilterByCPU(Instance& instance, NodeRuntimes& nodes) const
{
    auto filter = [&instance](Node* node, const RuntimeInfo* runtime) {
        auto availCPU = node->GetAvailableCPU(runtime->mRuntimeID);

        return instance.IsAvailableCpuOk(availCPU, *node);
    };

    FilterRuntimes(nodes, filter);
}

void Balancer::FilterByRAM(Instance& instance, NodeRuntimes& nodes) const
{
    auto filter = [&instance](Node* node, const RuntimeInfo* runtime) {
        auto availRAM = node->GetAvailableRAM(runtime->mRuntimeID);

        return instance.IsAvailableRamOk(availRAM, *node);
    };

    FilterRuntimes(nodes, filter);
}

void Balancer::FilterByNumInstances(NodeRuntimes& nodes) const
{
    auto filter
        = [](Node* node, const RuntimeInfo* runtime) { return !node->IsMaxNumInstancesReached(runtime->mRuntimeID); };

    FilterRuntimes(nodes, filter);
}

void Balancer::FilterTopPriorityNodes(NodeRuntimes& nodes) const
{
    if (nodes.IsEmpty()) {
        return;
    }

    using NodeRuntimes = Pair<Node*, StaticArray<const RuntimeInfo*, cMaxNumNodeRuntimes>>;

    auto topPriorityNode = nodes.Min([](const NodeRuntimes& left, const NodeRuntimes& right) {
        return left.mFirst->GetConfig().mPriority > right.mFirst->GetConfig().mPriority;
    });

    auto topPriority = topPriorityNode->mFirst->GetConfig().mPriority;

    (void)nodes.RemoveIf(
        [topPriority](const NodeRuntimes& item) { return item.mFirst->GetConfig().mPriority != topPriority; });
}

Error Balancer::PerformPolicyBalancing(Array<SharedPtr<Instance>>& instances)
{
    auto imageIndex = MakeUnique<oci::ImageIndex>(mAllocator);
    if (!imageIndex) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    for (auto& instance : instances) {
        const auto& info = instance->GetInfo();
        const auto& id   = info.mInstanceIdent;

        if (mInstanceManager->IsScheduled(id)) {
            continue;
        }

        // Check for running instance
        if (bool isInstanceRunning
            = !info.mManifestDigest.IsEmpty() && !info.mNodeID.IsEmpty() && !info.mRuntimeID.IsEmpty();
            !isInstanceRunning) {
            continue;
        }

        // Load image descriptor
        if (auto err = mImageInfoProvider->GetImageIndex(info.mIndexDigest, *imageIndex); !err.IsNone()) {
            LOG_ERR() << "Can't get image index" << Log::Field("instance", id)
                      << Log::Field("indexDigest", info.mIndexDigest) << Log::Field(err);

            continue;
        }

        auto cmpDigest = [&instance](const oci::IndexContentDescriptor& descriptor) {
            return descriptor.mDigest == instance->GetInfo().mManifestDigest;
        };
        auto imageDescriptor = imageIndex->mManifests.FindIf(cmpDigest);

        if (imageDescriptor == imageIndex->mManifests.end()) {
            LOG_ERR() << "Can't find image descriptor" << Log::Field("instance", id);

            instance->SetError(AOS_ERROR_WRAP(ErrorEnum::eNotFound));

            continue;
        }

        // Load configs
        auto releaseConfigs = DeferRelease([&instance]() { instance->ResetConfigs(); });

        if (auto err = instance->LoadConfigs(*imageDescriptor); !err.IsNone()) {
            LOG_ERR() << "Can't load configs" << Log::Field("instance", id) << Log::Field(err);

            instance->SetError(err);

            continue;
        }

        // Check balancing policy
        if (instance->GetBalancingPolicy() != oci::BalancingPolicyEnum::eDisabled) {
            continue;
        }

        LOG_DBG() << "Perform policy balancing" << Log::Field("instance", id) << Log::Field("nodeID", info.mNodeID);

        auto node = mNodeManager->FindNode(info.mNodeID);
        if (!node) {
            LOG_WRN() << "Can't find node for instance" << Log::Field("instance", id)
                      << Log::Field("nodeID", info.mNodeID);
            continue;
        }

        if (!node->IsConnected() || node->GetInfo().mState != NodeStateEnum::eProvisioned) {
            LOG_WRN() << "Node is skipped from balancing" << Log::Field("nodeID", info.mNodeID);

            continue;
        }

        if (auto err = mInstanceManager->ScheduleInstance(instance, *node, info.mRuntimeID); !err.IsNone()) {
            LOG_WRN() << "Can't schedule instance" << Log::Field("instance", id) << Log::Field(AOS_ERROR_WRAP(err));

            continue;
        }
    }

    return ErrorEnum::eNone;
}

Error Balancer::UpdateMonitoringData(bool isInitialUpdate)
{
    for (auto& node : mNodeManager->GetNodes()) {
        // Only connected provisioned nodes participate in scheduling. Nevertheless, paused nodes must still remain in
        // mNodes so stop instance requests can be sent to them. Still, GetAverageMonitoring can fail, so skip
        // monitoring data request for non-provisioned or disconnected nodes.
        if (!node.IsConnected() || node.GetInfo().mState != NodeStateEnum::eProvisioned) {
            continue;
        }
        const auto& nodeID = node.GetInfo().mNodeID;

        auto nodeMonitoring = MakeUnique<monitoring::NodeMonitoringData>(mAllocator);
        if (!nodeMonitoring) {
            return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
        }

        // Monitoring data immediately after startup is not availble.
        // Assign zero consumption on start.
        if (!isInitialUpdate) {
            if (auto err = mMonitorProvider->GetAverageMonitoring(nodeID, *nodeMonitoring); !err.IsNone()) {
                return AOS_ERROR_WRAP(err);
            }
        }

        mInstanceManager->UpdateMonitoringData(nodeMonitoring->mInstances);
        node.UpdateMonitoringData(*nodeMonitoring);
    }

    return ErrorEnum::eNone;
}

Error Balancer::PrepareForBalancing(bool rebalancing, bool isInitialUpdate)
{
    if (auto err = UpdateMonitoringData(isInitialUpdate); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto err = mInstanceManager->PrepareForBalancing(); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto err = mNodeManager->PrepareForBalancing(rebalancing); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

} // namespace aos::cm::launcher
