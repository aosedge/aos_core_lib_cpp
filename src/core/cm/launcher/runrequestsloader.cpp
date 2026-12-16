/*
 * Copyright (C) 2025 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/common/tools/logger.hpp>

#include "dependencychecker.hpp"
#include "runrequestsloader.hpp"

namespace aos::cm::launcher {

void RunRequestsLoader::Init(AllocatorItf& allocator, StorageItf& storage, InstanceManager& instanceManager,
    ImageInfoProvider& imageInfoProvider)
{
    mAllocator         = &allocator;
    mStorage           = &storage;
    mInstanceManager   = &instanceManager;
    mImageInfoProvider = &imageInfoProvider;
}

Error RunRequestsLoader::Save(const Array<RunInstanceRequest>& requests)
{
    if (auto err = mRunRequests.Assign(requests); !err.IsNone()) {
        return err;
    }

    auto depths = MakeUnique<StaticArray<size_t, cMaxNumInstances>>(mAllocator);
    if (!depths) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    if (auto err = NormalizePriorities(*depths); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto err = SortRequests(*depths); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return mStorage->SaveRunRequests(mRunRequests);
}

Error RunRequestsLoader::SortRequests(Array<size_t>& depths)
{
    auto swapRequest = MakeUnique<RunInstanceRequest>(mAllocator);
    if (!swapRequest) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    // The instances are scheduled in the requests order. Within the same priority, the deeper dependency goes first,
    // so a dependent doesn't take the resources of its dependency. The item ID makes the order deterministic.
    auto less = [this, &depths](size_t left, size_t right) {
        const auto& leftRequest  = mRunRequests[left];
        const auto& rightRequest = mRunRequests[right];

        if (leftRequest.mPriority != rightRequest.mPriority) {
            return leftRequest.mPriority > rightRequest.mPriority;
        }

        if (depths[left] != depths[right]) {
            return depths[left] > depths[right];
        }

        return leftRequest.mItemID < rightRequest.mItemID;
    };

    for (size_t i = 1; i < mRunRequests.Size(); i++) {
        for (size_t j = i; j > 0 && less(j, j - 1); j--) {
            *swapRequest        = mRunRequests[j];
            mRunRequests[j]     = mRunRequests[j - 1];
            mRunRequests[j - 1] = *swapRequest;

            auto depth    = depths[j];
            depths[j]     = depths[j - 1];
            depths[j - 1] = depth;
        }
    }

    return ErrorEnum::eNone;
}

Error RunRequestsLoader::NormalizePriorities(Array<size_t>& depths)
{
    using DependencyArray = StaticArray<uint16_t, oci::cMaxNumRuntimeDeps>;

    auto dependencies = MakeUnique<StaticArray<DependencyArray, cMaxNumInstances>>(mAllocator);
    auto priorities   = MakeUnique<StaticArray<size_t, cMaxNumInstances>>(mAllocator);
    auto imageIndex   = MakeUnique<oci::ImageIndex>(mAllocator);
    auto itemConfig   = MakeUnique<oci::ItemConfig>(mAllocator);

    if (!dependencies || !priorities || !imageIndex || !itemConfig) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    for (const auto& request : mRunRequests) {
        if (auto err = dependencies->EmplaceBack(); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }

        if (auto err = priorities->PushBack(request.mPriority); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }

        // Errors of loading the item are reported when the instances are scheduled to nodes, and missing dependencies
        // are reported by the dependency check.
        if (auto err = GetIndexItemConfig(*mImageInfoProvider, request.mIndexDigest, *imageIndex, *itemConfig);
            !err.IsNone()) {
            continue;
        }

        for (const auto& dependency : itemConfig->mRuntimesDeps) {
            auto depRequest = mRunRequests.FindIf([&dependency](const RunInstanceRequest& candidate) {
                return MatchDependency(dependency, candidate.mUpdateItemType, candidate.mItemID, candidate.mVersion);
            });

            if (depRequest == mRunRequests.end()) {
                continue;
            }

            if (auto err = dependencies->Back().PushBack(static_cast<uint16_t>(depRequest - mRunRequests.begin()));
                !err.IsNone()) {
                return AOS_ERROR_WRAP(err);
            }
        }
    }

    // Raise priority of dependencies to the priority of their dependents. Repeat until no priority is raised to
    // propagate it through dependency chains. Priorities only grow up to the highest one, so it ends on cycles as well.
    for (bool raised = true; raised;) {
        raised = false;

        for (size_t i = 0; i < dependencies->Size(); i++) {
            for (auto dep : (*dependencies)[i]) {
                if ((*priorities)[dep] < (*priorities)[i]) {
                    (*priorities)[dep] = (*priorities)[i];
                    raised             = true;
                }
            }
        }
    }

    // The depth of a dependency is greater than the depths of its dependents. The depth is limited by the number of
    // requests, so it ends on cycles as well.
    if (auto err = depths.Resize(mRunRequests.Size(), 0); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    for (bool deepened = true; deepened;) {
        deepened = false;

        for (size_t i = 0; i < dependencies->Size(); i++) {
            for (auto dep : (*dependencies)[i]) {
                if (depths[dep] <= depths[i] && depths[i] < mRunRequests.Size()) {
                    depths[dep] = depths[i] + 1;
                    deepened    = true;
                }
            }
        }
    }

    for (size_t i = 0; i < mRunRequests.Size(); i++) {
        auto& request = mRunRequests[i];

        if (request.mPriority == (*priorities)[i]) {
            continue;
        }

        LOG_WRN() << "Dependency priority raised" << Log::Field("itemID", request.mItemID)
                  << Log::Field("version", request.mVersion) << Log::Field("priority", request.mPriority)
                  << Log::Field("effectivePriority", (*priorities)[i]);

        request.mPriority = (*priorities)[i];
    }

    return ErrorEnum::eNone;
}

Error RunRequestsLoader::Load()
{
    mRunRequests.Clear();

    return mStorage->LoadRunRequests(mRunRequests);
}

void RunRequestsLoader::CreateInstances(const Array<Node>& nodes, Array<SharedPtr<Instance>>& instances)
{
    instances.Clear();

    for (const auto& request : mRunRequests) {
        if (request.mNumInstances == 0 && request.mUpdateItemType == UpdateItemTypeEnum::eComponent) {
            InstanceIdent instanceIdent {
                request.mItemID, request.mVersion, request.mSubjectInfo.mSubjectID, 0, request.mUpdateItemType};

            if (auto err = mInstanceManager->RemoveGeneratedInstances(request); !err.IsNone()) {
                LOG_ERR() << "Can't remove generated instances" << Log::Field("instance", instanceIdent)
                          << Log::Field(err);
            }

            if (auto err = GenerateInstances(request, nodes, instances); !err.IsNone()) {
                LOG_ERR() << "Can't generate instances" << Log::Field("instance", instanceIdent) << Log::Field(err);
            }

            continue;
        }

        for (size_t i = 0; i < request.mNumInstances; i++) {
            InstanceIdent instanceIdent {
                request.mItemID, request.mVersion, request.mSubjectInfo.mSubjectID, i, request.mUpdateItemType};

            auto [instance, createErr] = mInstanceManager->CreateInstance(request, i);
            if (!createErr.IsNone()) {
                LOG_ERR() << "Can't create instance" << Log::Field("instance", instanceIdent) << Log::Field(createErr);

                continue;
            }

            if (!mInstanceManager->IsSubjectEnabled(*instance)) {
                LOG_WRN() << "Subject is not enabled for instance" << Log::Field("instance", instanceIdent);

                mInstanceManager->DisableInstance(instance);
                continue;
            }

            if (auto err = instances.PushBack(instance); !err.IsNone()) {
                LOG_ERR() << "Can't add instance to array" << Log::Field("instance", instanceIdent)
                          << Log::Field(AOS_ERROR_WRAP(err));

                continue;
            }
        }
    }
}

Error RunRequestsLoader::GenerateInstances(
    const RunInstanceRequest& request, const Array<Node>& nodes, Array<SharedPtr<Instance>>& instances)
{
    auto imageIndex = MakeUnique<oci::ImageIndex>(mAllocator);
    if (!imageIndex) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    if (auto err = mImageInfoProvider->GetImageIndex(request.mIndexDigest, *imageIndex); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    auto combinedRuntimes = MakeUnique<CombinedRuntimesArray>(mAllocator);
    if (!combinedRuntimes) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    auto itemConfig = MakeUnique<oci::ItemConfig>(mAllocator);
    if (!itemConfig) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    if (auto err = CombinedRuntimes(*imageIndex, *combinedRuntimes, *itemConfig); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    CreateGeneratedInstances(request, nodes, *combinedRuntimes, instances);

    return ErrorEnum::eNone;
}

Error RunRequestsLoader::CombinedRuntimes(
    const oci::ImageIndex& imageIndex, CombinedRuntimesArray& combinedRuntimes, oci::ItemConfig& itemConfig)
{
    for (const auto& manifest : imageIndex.mManifests) {
        if (auto err = mImageInfoProvider->GetItemConfig(manifest, itemConfig); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }

        for (const auto& runtime : itemConfig.mRuntimes) {
            if (combinedRuntimes.Contains(runtime)) {
                continue;
            }

            if (auto err = combinedRuntimes.PushBack(runtime); !err.IsNone()) {
                LOG_WRN() << "Can't add runtime to combined list" << Log::Field("runtime", runtime)
                          << Log::Field(AOS_ERROR_WRAP(err));

                return AOS_ERROR_WRAP(err);
            }
        }
    }

    return ErrorEnum::eNone;
}

void RunRequestsLoader::CreateGeneratedInstances(const RunInstanceRequest& request, const Array<Node>& nodes,
    const CombinedRuntimesArray& combinedRuntimes, Array<SharedPtr<Instance>>& instances)
{
    for (const auto& node : nodes) {
        for (const auto& runtimeInfo : node.GetInfo().mRuntimes) {
            if (!combinedRuntimes.Contains(runtimeInfo.mRuntimeType)) {
                continue;
            }

            InstanceIdent instanceIdent {
                request.mItemID, request.mVersion, request.mSubjectInfo.mSubjectID, 0, request.mUpdateItemType};

            auto [instance, createErr]
                = mInstanceManager->CreateInstance(request, node.GetInfo().mNodeID, runtimeInfo.mRuntimeID, instances);
            if (!createErr.IsNone()) {
                LOG_ERR() << "Can't create instance" << Log::Field("instance", instanceIdent)
                          << Log::Field("runtime", runtimeInfo.mRuntimeType) << Log::Field(createErr);

                continue;
            }

            if (!mInstanceManager->IsSubjectEnabled(*instance)) {
                LOG_WRN() << "Subject is not enabled for instance" << Log::Field("instance", instanceIdent)
                          << Log::Field("runtime", runtimeInfo.mRuntimeType);

                mInstanceManager->DisableInstance(instance);
                continue;
            }

            if (auto err = instances.PushBack(instance); !err.IsNone()) {
                LOG_ERR() << "Can't add instance to array" << Log::Field("instance", instanceIdent)
                          << Log::Field("runtime", runtimeInfo.mRuntimeType) << Log::Field(AOS_ERROR_WRAP(err));

                continue;
            }
        }
    }
}

} // namespace aos::cm::launcher
