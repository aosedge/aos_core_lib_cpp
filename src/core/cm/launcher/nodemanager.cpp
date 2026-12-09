/*
 * Copyright (C) 2025 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/common/tools/logger.hpp>

#include "nodemanager.hpp"
#include "utils.hpp"

namespace aos::cm::launcher {

auto FilterActiveNodes(Array<Node>& array)
{
    auto cmp
        = [](const Node& node) { return node.IsConnected() && node.GetInfo().mState == NodeStateEnum::eProvisioned; };

    return Filter(array, cmp);
}

auto FilterConnectedNodes(Array<Node>& array)
{
    auto cmp = [](const Node& node) {
        return node.IsConnected()
            && (node.GetInfo().mState == NodeStateEnum::eProvisioned
                || node.GetInfo().mState == NodeStateEnum::ePaused);
    };

    return Filter(array, cmp);
}

/***********************************************************************************************************************
 * Public
 **********************************************************************************************************************/

void NodeManager::Init(AllocatorItf& allocator, nodeinfoprovider::NodeInfoProviderItf& nodeInfoProvider,
    unitconfig::NodeConfigProviderItf& nodeConfigProvider, InstanceRunnerItf& runner,
    OverrideEnvVarsProcessor& overrideEnvVarsProcessor)
{
    mAllocator                = &allocator;
    mNodeInfoProvider         = &nodeInfoProvider;
    mNodeConfigProvider       = &nodeConfigProvider;
    mRunner                   = &runner;
    mOverrideEnvVarsProcessor = &overrideEnvVarsProcessor;
}

Error NodeManager::Start()
{
    auto nodes = MakeUnique<StaticArray<StaticString<cIDLen>, cMaxNumNodes>>(mAllocator);
    if (!nodes) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    if (auto err = mNodeInfoProvider->GetAllNodeIDs(*nodes); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    LOG_DBG() << "Start node manager" << Log::Field("nodes", nodes->Size());

    auto nodeInfo = MakeUnique<UnitNodeInfo>(mAllocator);
    if (!nodeInfo) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    for (const auto& nodeID : *nodes) {
        if (auto err = mNodeInfoProvider->GetNodeInfo(nodeID, *nodeInfo); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }

        LOG_DBG() << "Get node info" << Log::Field("nodeID", nodeID) << Log::Field("state", nodeInfo->mState);

        // Add online provisioned node
        if (auto err = mNodes.EmplaceBack(); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }

        mNodes.Back().Init(*mAllocator, nodeInfo->mNodeID, *mNodeConfigProvider, *mRunner);
        (void)mNodes.Back().UpdateInfo(*nodeInfo);
    }

    return ErrorEnum::eNone;
}

Error NodeManager::Stop()
{
    mNodes.Clear();

    // Unlock waiting run requests.
    mNodesExpectedToSendStatus.Clear();

    if (auto err = mStatusUpdateCondVar.NotifyAll(); !err.IsNone()) {
        LOG_ERR() << "Can't notify status update" << Log::Field(AOS_ERROR_WRAP(err));
    }

    return ErrorEnum::eNone;
}

Error NodeManager::PrepareForBalancing(bool rebalancing)
{
    // Launcher utilizes scheduling implementation to load SM data for active instances on startup
    // so we need to prepare for balancing all nodes.
    for (auto& node : mNodes) {
        node.PrepareForBalancing(rebalancing);
    }

    return ErrorEnum::eNone;
}

Error NodeManager::LoadSMDataForActiveInstances(
    const Array<SharedPtr<Instance>>& instances, ImageInfoProvider& imageInfoProvider)
{
    for (const auto& instance : instances) {
        const auto& nodeID         = instance->GetInfo().mNodeID;
        const auto& instanceID     = instance->GetInfo().mInstanceIdent;
        const auto& runtimeID      = instance->GetInfo().mRuntimeID;
        const auto& manifestDigest = instance->GetInfo().mManifestDigest;

        if (nodeID.IsEmpty()) {
            continue;
        }

        auto* node = FindNode(nodeID);
        if (node == nullptr) {
            LOG_ERR() << "Can't find node" << Log::Field("instanceID", instanceID) << Log::Field("nodeID", nodeID)
                      << Log::Field(AOS_ERROR_WRAP(ErrorEnum::eNotFound));

            continue;
        }

        auto imageDescriptor = MakeUnique<oci::IndexContentDescriptor>(mAllocator);
        if (!imageDescriptor) {
            LOG_ERR() << "Can't allocate image descriptor" << Log::Field("instanceID", instanceID)
                      << Log::Field(AOS_ERROR_WRAP(ErrorEnum::eNoMemory));

            continue;
        }

        if (auto findDescErr = FindImageDescriptor(
                instance->GetInfo().mIndexDigest, manifestDigest, imageInfoProvider, *imageDescriptor);
            !findDescErr.IsNone()) {
            LOG_ERR() << "Can't find image descriptor" << Log::Field("instanceID", instanceID)
                      << Log::Field("manifestDigest", manifestDigest) << Log::Field(AOS_ERROR_WRAP(findDescErr));

            continue;
        }

        auto releaseConfigs = DeferRelease([&instance]() { instance->ResetConfigs(); });
        if (auto err = instance->LoadConfigs(*imageDescriptor); !err.IsNone()) {
            LOG_ERR() << "Can't load instance configs" << Log::Field("instanceID", instanceID)
                      << Log::Field(AOS_ERROR_WRAP(err));

            continue;
        }

        if (auto err = instance->LoadSMInfo(*node, runtimeID); !err.IsNone()) {
            LOG_ERR() << "Can't load instance" << Log::Field("nodeID", nodeID) << Log::Field("instanceID", instanceID)
                      << Log::Field(AOS_ERROR_WRAP(err));

            continue;
        }
    }

    return ErrorEnum::eNone;
}

Error NodeManager::NotifyNodeStatusReceived(const String& nodeID)
{
    auto node = FindNode(nodeID);
    if (node == nullptr) {
        // Create new node for cases when status is received before node info.
        if (auto err = mNodes.EmplaceBack(); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }

        mNodes.Back().Init(*mAllocator, nodeID, *mNodeConfigProvider, *mRunner);

        node = FindNode(nodeID);
    }

    if (node == nullptr) {
        return AOS_ERROR_WRAP(Error(ErrorEnum::eNotFound, "node not found"));
    }

    node->NotifyInstanceStatusReceived();

    if (node->IsConnected() && mNodesExpectedToSendStatus.Remove(nodeID) != 0) {
        if (auto err = mStatusUpdateCondVar.NotifyAll(); !err.IsNone()) {
            LOG_ERR() << "Can't notify status update" << Log::Field(AOS_ERROR_WRAP(err));
        }
    }

    return ErrorEnum::eNone;
}

Error NodeManager::GetConnectedNodes(Array<Node*>& nodes)
{
    nodes.Clear();

    for (auto& node : FilterActiveNodes(mNodes)) {
        if (auto err = nodes.PushBack(&node); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    }

    nodes.Sort([](const Node* left, const Node* right) {
        if (left->GetConfig().mPriority == right->GetConfig().mPriority) {
            return left->GetInfo().mNodeID < right->GetInfo().mNodeID;
        }

        return left->GetConfig().mPriority > right->GetConfig().mPriority;
    });

    return ErrorEnum::eNone;
}

Node* NodeManager::FindNode(const String& nodeID)
{
    auto it = mNodes.FindIf([&nodeID](const Node& node) { return node.GetInfo().mNodeID == nodeID; });

    return it != mNodes.end() ? it : nullptr;
}

Array<Node>& NodeManager::GetNodes()
{
    return mNodes;
}

Error NodeManager::ApplyOverrideEnvVars(const Array<SharedPtr<Instance>>& instances)
{
    Error firstErr;
    auto  overrideEnvVars = mOverrideEnvVarsProcessor->GetOverrideEnvVars();

    for (auto& instance : instances) {
        if (auto [changed, err] = instance->OverrideEnvVars(*overrideEnvVars); !err.IsNone()) {
            LOG_ERR() << "Can't override env vars" << Log::Field("instance", instance->GetInfo().mInstanceIdent)
                      << Log::Field(err);

            if (firstErr.IsNone()) {
                firstErr = err;
            }
        }
    }

    return firstErr;
}

Error NodeManager::SendScheduledInstances(
    UniqueLock<Mutex>& lock, const Array<SharedPtr<Instance>>& scheduledInstances, InstanceManager& instanceManager)
{
    Error firstErr;
    if (auto err = ApplyOverrideEnvVars(scheduledInstances); !err.IsNone()) {
        return err;
    }

    auto statuses = MakeUnique<InstanceStatusArray>(mAllocator);
    if (!statuses) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    // Send to all connected nodes, including paused ones. Paused nodes are excluded from scheduling,
    // so this results in stopping their currently running instances.
    for (auto& node : FilterConnectedNodes(mNodes)) {
        auto err = node.SendScheduledInstances(scheduledInstances, *statuses);
        if (err.IsNone()) {
            err = instanceManager.UpdateRunningInstances(node.GetInfo().mNodeID, *statuses);
        }

        if (!err.IsNone()) {
            LOG_ERR() << "Can't send instance update" << Log::Field("nodeID", node.GetInfo().mNodeID)
                      << Log::Field(err);

            if (firstErr.IsNone()) {
                firstErr = err;
            }
        }
    }

    if (!firstErr.IsNone()) {
        return firstErr;
    }

    // Wait for node statuses
    mNodesExpectedToSendStatus.Clear();

    for (const auto& node : FilterConnectedNodes(mNodes)) {
        if (auto err = mNodesExpectedToSendStatus.PushBack(node.GetInfo().mNodeID); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    }

    if (auto err
        = mStatusUpdateCondVar.Wait(lock, cStatusUpdateTimeout, [&]() { return mNodesExpectedToSendStatus.IsEmpty(); });
        !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    mOverrideEnvVarsProcessor->SendStatuses();

    return ErrorEnum::eNone;
}

Error NodeManager::ResendInstances(UniqueLock<Mutex>& lock, const Array<StaticString<cIDLen>>& updatedNodes,
    const Array<SharedPtr<Instance>>& activeInstances, InstanceManager& instanceManager, bool forceResend)
{
    Error firstErr;
    if (auto err = ApplyOverrideEnvVars(activeInstances); !err.IsNone()) {
        return err;
    }

    auto statuses = MakeUnique<InstanceStatusArray>(mAllocator);
    if (!statuses) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    mNodesExpectedToSendStatus.Clear();

    // Include paused connected nodes so running instances can still be stopped on resend.
    for (auto& node : FilterConnectedNodes(mNodes)) {
        if (!updatedNodes.Contains(node.GetInfo().mNodeID)) {
            continue;
        }

        auto [isRequestSent, sendErr]
            = node.ResendInstances(activeInstances, instanceManager.GetRunningInstances(), forceResend, *statuses);
        if (sendErr.IsNone() && isRequestSent) {
            sendErr = instanceManager.UpdateRunningInstances(node.GetInfo().mNodeID, *statuses);
        }

        if (!sendErr.IsNone()) {
            LOG_ERR() << "Can't send instance update" << Log::Field("nodeID", node.GetInfo().mNodeID)
                      << Log::Field(sendErr);

            if (firstErr.IsNone()) {
                firstErr = sendErr;
            }
        }

        if (isRequestSent) {
            if (auto err = mNodesExpectedToSendStatus.PushBack(node.GetInfo().mNodeID);
                !err.IsNone() && firstErr.IsNone()) {
                firstErr = AOS_ERROR_WRAP(err);
            }
        }
    }

    if (!firstErr.IsNone()) {
        return firstErr;
    }

    if (auto err
        = mStatusUpdateCondVar.Wait(lock, cStatusUpdateTimeout, [&]() { return mNodesExpectedToSendStatus.IsEmpty(); });
        !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    mOverrideEnvVarsProcessor->SendStatuses();

    return ErrorEnum::eNone;
}

bool NodeManager::UpdateNodeInfo(const UnitNodeInfo& info)
{
    // Don't wait for instanse status for unprovisioned nodes(offline/online doesnt matter)
    if (info.mState != NodeStateEnum::eProvisioned && info.mState != NodeStateEnum::ePaused
        && mNodesExpectedToSendStatus.Remove(info.mNodeID) != 0) {
        if (auto err = mStatusUpdateCondVar.NotifyAll(); !err.IsNone()) {
            LOG_ERR() << "Can't notify status update" << Log::Field(AOS_ERROR_WRAP(err));
        }
    }

    auto* node = FindNode(info.mNodeID);
    if (node != nullptr) {
        return node->UpdateInfo(info);
    } else {
        if (auto err = mNodes.EmplaceBack(); !err.IsNone()) {
            LOG_ERR() << "Can't add new node" << Log::Field(AOS_ERROR_WRAP(err));

            return false;
        }

        mNodes.Back().Init(*mAllocator, info.mNodeID, *mNodeConfigProvider, *mRunner);
        (void)mNodes.Back().UpdateInfo(info);

        return true;
    }
}

/***********************************************************************************************************************
 * Private
 **********************************************************************************************************************/

Error NodeManager::FindImageDescriptor(const String& indexDigest, const String& manifestDigest,
    ImageInfoProvider& imageInfoProvider, oci::IndexContentDescriptor& imageDescriptor)
{
    auto imageIndex = MakeUnique<oci::ImageIndex>(mAllocator);
    if (!imageIndex) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    if (auto err = imageInfoProvider.GetImageIndex(indexDigest, *imageIndex); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    auto ptr = imageIndex->mManifests.FindIf(
        [&](const oci::IndexContentDescriptor& descriptor) { return descriptor.mDigest == manifestDigest; });
    if (ptr == imageIndex->mManifests.end()) {
        return AOS_ERROR_WRAP(ErrorEnum::eNotFound);
    }

    imageDescriptor = *ptr;

    return ErrorEnum::eNone;
}

} // namespace aos::cm::launcher
