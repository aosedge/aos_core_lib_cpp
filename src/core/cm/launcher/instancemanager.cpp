/*
 * Copyright (C) 2025 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "instancemanager.hpp"

#include <core/common/tools/logger.hpp>

namespace aos::cm::launcher {

/***********************************************************************************************************************
 * Private
 **********************************************************************************************************************/

template <typename Predicate>
Error InstanceManager::RemoveInstances(Array<SharedPtr<Instance>>& instances, Predicate predicate) const
{
    Error firstErr;
    for (auto instance = instances.begin(); instance != instances.end();) {
        if (predicate(*instance)) {
            if (auto err = (*instance)->Remove(); !err.IsNone() && firstErr.IsNone()) {
                firstErr = err;
            }

            instance = instances.Erase(instance);
        } else {
            instance++;
        }
    }

    return firstErr;
}

/***********************************************************************************************************************
 * Public
 **********************************************************************************************************************/

Error InstanceManager::Init(AllocatorItf& allocator, const Config& config,
    common::imagemanager::ItemInfoProviderItf& itemInfoProvider, storagestate::StorageStateItf& storageState,
    oci::OCISpecItf& ociSpec, IdentifierPoolValidator gidValidator, IdentifierPoolValidator uidValidator,
    StorageItf& storage)
{
    mAllocator = &allocator;
    mConfig    = config;
    mStorage   = &storage;

    mImageInfoProvider.Init(allocator, itemInfoProvider, ociSpec);
    mStorageState.Init(allocator, storageState);

    if (auto err = mUIDPool.Init(uidValidator); !err.IsNone()) {
        return err;
    }

    if (auto err = mGIDPool.Init(gidValidator); !err.IsNone()) {
        return err;
    }

    return ErrorEnum::eNone;
}

Error InstanceManager::Start()
{
    if (auto err = mStorageState.Start(); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto err = LoadInstancesFromStorage(); !err.IsNone()) {
        LOG_ERR() << "Can't load instances from storage" << Log::Field(err);

        return err;
    }

    if (auto err = ClearInstancesWithDeletedImages(); !err.IsNone()) {
        LOG_ERR() << "Can't clear instances with deleted service" << Log::Field(err);

        return err;
    }

    if (auto err = RemoveOutdatedInstances(); !err.IsNone()) {
        LOG_ERR() << "Can't remove outdated instances" << Log::Field(err);

        return err;
    }

    auto onCleanTimerTick = [this](void*) {
        if (auto rmErr = RemoveOutdatedInstances(); !rmErr.IsNone()) {
            LOG_ERR() << "Can't remove outdated instances" << Log::Field(rmErr);
        }
    };

    if (auto err = mCleanInstancesTimer.Start(cRemovePeriod, onCleanTimerTick, false); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    auto onInitTimerExpired = [this](void*) { (void)SetExpiredStatus(); };

    if (auto err = mInitTimer.Start(mConfig.mNodesConnectionTimeout, onInitTimerExpired); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error InstanceManager::Stop()
{
    if (auto err = mCleanInstancesTimer.Stop(Timer::StopMode::WaitForCallbacks); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto err = mInitTimer.Stop(Timer::StopMode::WaitForCallbacks); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto err = mUIDPool.Clear(); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto err = mGIDPool.Clear(); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto err = mStorageState.Stop(); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    mActiveInstances.Clear();
    mScheduledInstances.Clear();
    mCachedInstances.Clear();
    mPersistentComponents.Clear();
    mRunningInstances.Clear();

    return ErrorEnum::eNone;
}

Error InstanceManager::PrepareForBalancing()
{
    if (auto err = mStorageState.PrepareForBalancing(); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    mScheduledInstances.Clear();

    return ErrorEnum::eNone;
}

Array<SharedPtr<Instance>>& InstanceManager::GetActiveInstances()
{
    return mActiveInstances;
}

Array<SharedPtr<Instance>>& InstanceManager::GetCachedInstances()
{
    return mCachedInstances;
}

Array<SharedPtr<Instance>>& InstanceManager::GetScheduledInstances()
{
    return mScheduledInstances;
}

Array<InstanceStatus>& InstanceManager::GetPersistentComponents()
{
    return mPersistentComponents;
}

Array<InstanceStatus>& InstanceManager::GetRunningInstances()
{
    return mRunningInstances;
}

Error InstanceManager::UpdateStatus(const InstanceStatus& status)
{
    Error firstErr;
    auto& statuses = status.mPersistent ? mPersistentComponents : mRunningInstances;

    auto existing = statuses.FindIf([&status](const InstanceStatus& item) {
        return static_cast<const InstanceIdent&>(item) == static_cast<const InstanceIdent&>(status);
    });

    bool missingStatus = existing == statuses.end();

    if (!missingStatus) {
        *existing = status;
    }

    bool missingActiveInstance = false;

    if (!status.mPersistent) {
        auto instance = FindActiveInstance(static_cast<const InstanceIdent&>(status));
        if (instance) {
            if (auto err = ApplyNodeStatus(*instance, status); !err.IsNone()) {
                firstErr = err;
            }
        } else {
            missingActiveInstance = true;
        }
    }

    if (missingActiveInstance || missingStatus) {
        LOG_WRN() << "Received status for instance missing in"
                  << (missingActiveInstance ? " \'active instance list\'" : "")
                  << (missingStatus ? " \'status list\'" : "")
                  << Log::Field("instance", static_cast<const InstanceIdent&>(status));
    }

    return firstErr;
}

RetWithError<SharedPtr<Instance>> InstanceManager::CreateInstance(const RunInstanceRequest& request, uint64_t index)
{
    auto id = InstanceIdent {
        request.mItemID, request.mVersion, request.mSubjectInfo.mSubjectID, index, request.mUpdateItemType};
    if (auto instance = FindReadyInstance(id); instance) {
        if (auto err = UpdateFromRequest(*instance, request); !err.IsNone()) {
            return {nullptr, err};
        }

        return {instance, ErrorEnum::eNone};
    }

    auto instanceInfo = CreateInfo(id, "", "", request);
    if (!instanceInfo) {
        return {nullptr, AOS_ERROR_WRAP(ErrorEnum::eNoMemory)};
    }

    if (auto err = mStorage->AddInstance(*instanceInfo); !err.IsNone()) {
        return {nullptr, AOS_ERROR_WRAP(err)};
    }

    return CreateInstance(*instanceInfo);
}

RetWithError<SharedPtr<Instance>> InstanceManager::CreateInstance(const RunInstanceRequest& request,
    const String& nodeID, const String& runtimeID, const Array<SharedPtr<Instance>>& newInstances)
{
    if (auto instance
        = FindReadyInstance(request.mItemID, request.mSubjectInfo.mSubjectID, nodeID, runtimeID, request.mVersion);
        instance) {
        if (auto err = UpdateFromRequest(*instance, request); !err.IsNone()) {
            return {nullptr, err};
        }

        return {instance, ErrorEnum::eNone};
    }

    auto index = FindIndexForNewInstance(request.mItemID, request.mSubjectInfo.mSubjectID, request.mVersion);
    index      = Max(index,
             FindIndexForNewInstance(newInstances, request.mItemID, request.mSubjectInfo.mSubjectID, request.mVersion));

    auto id = InstanceIdent {
        request.mItemID, request.mVersion, request.mSubjectInfo.mSubjectID, index, request.mUpdateItemType};
    auto instanceInfo = CreateInfo(id, nodeID, runtimeID, request);
    if (!instanceInfo) {
        return {nullptr, AOS_ERROR_WRAP(ErrorEnum::eNoMemory)};
    }

    if (auto err = mStorage->AddInstance(*instanceInfo); !err.IsNone()) {
        return {nullptr, AOS_ERROR_WRAP(err)};
    }

    return CreateInstance(*instanceInfo);
}

Error InstanceManager::RemoveGeneratedInstances(const RunInstanceRequest& request)
{
    if (request.mUpdateItemType != UpdateItemTypeEnum::eComponent) {
        return ErrorEnum::eNone;
    }

    auto matchRequest = [&request](const SharedPtr<Instance>& instance) {
        const auto& info = instance->GetInfo();

        return info.mInstanceIdent.mType == UpdateItemTypeEnum::eComponent
            && info.mInstanceIdent.mItemID == request.mItemID
            && info.mInstanceIdent.mSubjectID == request.mSubjectInfo.mSubjectID
            && info.mInstanceIdent.mVersion == request.mVersion && info.mDisableRebalancing;
    };

    auto firstErr = RemoveInstances(mActiveInstances, matchRequest);

    if (auto cachedErr = RemoveInstances(mCachedInstances, matchRequest); firstErr.IsNone() && !cachedErr.IsNone()) {
        firstErr = cachedErr;
    }

    return firstErr;
}

Error InstanceManager::SubmitScheduledInstances()
{
    for (const auto& instance : mActiveInstances) {
        auto isStashed = mScheduledInstances.ContainsIf(
            [&instance](const SharedPtr<Instance>& item) { return instance.Get() == item.Get(); });

        // Cache deleted instances
        if (!isStashed) {
            if (auto err = instance->Cache(); !err.IsNone()) {
                const auto& id = instance->GetInfo().mInstanceIdent;

                LOG_ERR() << "Cache instance failed" << Log::Field("instanceID", id) << AOS_ERROR_WRAP(err);
            }

            (void)mCachedInstances.PushBack(instance);
        }
    }

    mActiveInstances = mScheduledInstances;
    (void)mCachedInstances.RemoveIf([this](const SharedPtr<Instance>& instance) {
        return mActiveInstances.ContainsIf(
            [instance](const SharedPtr<Instance>& item) { return instance.Get() == item.Get(); });
    });

    mScheduledInstances.Clear();

    ClearCacheIfLimitReached();

    return ErrorEnum::eNone;
}

void InstanceManager::DisableInstance(const SharedPtr<Instance>& instance)
{
    if (auto err = instance->Cache(true); !err.IsNone()) {
        const auto& id = instance->GetInfo().mInstanceIdent;

        LOG_ERR() << "Disable instance failed" << Log::Field("instanceID", id) << AOS_ERROR_WRAP(err);
    }

    (void)mCachedInstances.PushBack(instance);

    (void)mScheduledInstances.Remove(instance);
    (void)mActiveInstances.Remove(instance);

    ClearCacheIfLimitReached();
}

void InstanceManager::ClearCacheIfLimitReached()
{
    // Cache shares the allocator budget with active/scheduled instances. Drop the whole cache once the
    // allowed number of instances is reached.
    // Storage can hold at most cMaxNumInstances instances (active + cached are persisted), so keep their
    // total within that limit and drop the cache once it is reached.
    if (mScheduledInstances.Size() + mActiveInstances.Size() + mCachedInstances.Size() < 2 * cMaxNumInstances - 1
        && mActiveInstances.Size() + mCachedInstances.Size() <= cMaxNumInstances) {
        return;
    }

    for (const auto& instance : mCachedInstances) {
        if (auto err = instance->Remove(); !err.IsNone()) {
            LOG_ERR() << "Remove cached instance failed" << Log::Field("instanceID", instance->GetInfo().mInstanceIdent)
                      << AOS_ERROR_WRAP(err);
        }
    }

    mCachedInstances.Clear();
}

SharedPtr<Instance> InstanceManager::FindActiveInstance(const InstanceIdent& id)
{
    return FindInstance(mActiveInstances, id);
}

SharedPtr<Instance> InstanceManager::FindScheduledInstance(const InstanceIdent& id)
{
    return FindInstance(mScheduledInstances, id);
}

SharedPtr<Instance> InstanceManager::FindCachedInstance(const InstanceIdent& id)
{
    return FindInstance(mCachedInstances, id);
}

SharedPtr<Instance> InstanceManager::FindActiveInstanceByRuntime(const InstanceIdent& id, const String& runtimeID)
{
    auto it = mActiveInstances.FindIf([&id, &runtimeID](const SharedPtr<Instance>& instance) {
        return instance->GetInfo().mInstanceIdent == id && instance->GetStatus().mRuntimeID == runtimeID;
    });

    return it != mActiveInstances.end() ? *it : SharedPtr<Instance>();
}

InstanceStatus* InstanceManager::FindPersistentComponent(const InstanceIdent& id)
{
    auto component = mPersistentComponents.FindIf(
        [&id](const InstanceStatus& status) { return static_cast<const InstanceIdent&>(status) == id; });

    return component != mPersistentComponents.end() ? component : nullptr;
}

void InstanceManager::UpdateMonitoringData(const Array<monitoring::InstanceMonitoringData>& monitoringData)
{
    for (const auto& instanceData : monitoringData) {
        if (auto instance = FindActiveInstanceByRuntime(instanceData.mInstanceIdent, instanceData.mRuntimeID);
            instance) {
            instance->UpdateMonitoringData(instanceData.mMonitoringData);
        }
    }
}

/***********************************************************************************************************************
 * Private
 **********************************************************************************************************************/

Error InstanceManager::SetStatus(Array<InstanceStatus>& statuses, const InstanceStatus& status) const
{
    if (auto existing = statuses.FindIf([&status](const InstanceStatus& item) {
            return static_cast<const InstanceIdent&>(item) == static_cast<const InstanceIdent&>(status);
        });
        existing != statuses.end()) {
        *existing = status;

        return ErrorEnum::eNone;
    }

    if (auto err = statuses.EmplaceBack(status); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error InstanceManager::LoadInstancesFromStorage()
{
    mActiveInstances.Clear();
    mCachedInstances.Clear();

    auto instances = MakeUnique<StaticArray<InstanceInfo, cMaxNumInstances>>(mAllocator);
    if (!instances) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    if (auto err = mStorage->LoadActiveInstances(*instances); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    LOG_DBG() << "Load active instances" << Log::Field("instances", instances->Size());

    for (const auto& instance : *instances) {
        if (auto err = LoadInstanceFromStorage(instance); !err.IsNone()) {
            LOG_ERR() << "Can't load instance from storage" << Log::Field("instance", instance.mInstanceIdent)
                      << Log::Field(err);

            continue;
        }
    }

    if (auto err = LoadInstanceStatuses(); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error InstanceManager::LoadInstanceFromStorage(const InstanceInfo& info)
{
    auto [instance, createErr] = CreateInstance(info);
    if (!createErr.IsNone()) {
        return createErr;
    }

    if (info.mState == InstanceStateEnum::eActive) {
        LOG_DBG() << "Load active instance" << Log::Field("instanceID", instance->GetInfo().mInstanceIdent)
                  << Log::Field("nodeID", instance->GetStatus().mNodeID);

        if (auto err = mActiveInstances.EmplaceBack(instance); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    } else {
        LOG_DBG() << "Load cached instance" << Log::Field("instanceID", instance->GetInfo().mInstanceIdent);

        if (auto err = mCachedInstances.EmplaceBack(instance); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    }

    return ErrorEnum::eNone;
}

Error InstanceManager::LoadInstanceStatuses()
{
    for (const auto& instance : mActiveInstances) {
        if (!instance->GetInfo().mNodeID.IsEmpty()) {
            if (auto err = mRunningInstances.EmplaceBack(instance->GetStatus()); !err.IsNone()) {
                return AOS_ERROR_WRAP(err);
            }
        }
    }

    return ErrorEnum::eNone;
}

Error InstanceManager::SetExpiredStatus() const
{
    for (auto& instance : mActiveInstances) {
        if (instance->GetStatus().mState == aos::InstanceStateEnum::eActivating) {
            instance->SetError(AOS_ERROR_WRAP(ErrorEnum::eFailed));
        }
    }

    return ErrorEnum::eNone;
}

Error InstanceManager::RemoveOutdatedInstances()
{
    Error firstErr;
    auto  now = Time::Now();

    for (auto instance = mCachedInstances.begin(); instance != mCachedInstances.end();) {
        if (now.Sub((*instance)->GetInfo().mTimestamp) >= mConfig.mInstanceTTL) {
            if (auto err = (*instance)->Remove(); !err.IsNone() && firstErr.IsNone()) {
                firstErr = err;
            }

            instance = mCachedInstances.Erase(instance);
        } else {
            instance++;
        }
    }

    return firstErr;
}

Error InstanceManager::ClearInstancesWithDeletedImages()
{
    auto activeCmp = [](const SharedPtr<Instance>& instance) {
        if (instance->IsImageValid()) {
            return false;
        }

        LOG_DBG() << "Image invalid for running instance: "
                  << Log::Field("instanceID", instance->GetInfo().mInstanceIdent);

        return true;
    };

    auto cachedCmp = [](const SharedPtr<Instance>& instance) {
        if (instance->IsImageValid()) {
            return false;
        }

        LOG_DBG() << "Image invalid for cached instance: "
                  << Log::Field("instanceID", instance->GetInfo().mInstanceIdent);

        return true;
    };

    auto firstErr = RemoveInstances(mActiveInstances, activeCmp);
    if (auto cachedErr = RemoveInstances(mCachedInstances, cachedCmp); firstErr.IsNone() && !cachedErr.IsNone()) {
        firstErr = cachedErr;
    }

    return firstErr;
}

RetWithError<SharedPtr<Instance>> InstanceManager::CreateInstance(const InstanceInfo& info)
{
    ClearCacheIfLimitReached();

    SharedPtr<Instance> newInstance;

    switch (info.mInstanceIdent.mType.GetValue()) {
    case UpdateItemTypeEnum::eService:
        newInstance = MakeShared<ServiceInstance>(
            mAllocator, *mAllocator, info, mUIDPool, mGIDPool, *mStorage, mStorageState, mImageInfoProvider);
        break;

    case UpdateItemTypeEnum::eComponent:
        newInstance = MakeShared<ComponentInstance>(mAllocator, *mAllocator, info, *mStorage, mImageInfoProvider);
        break;

    default:
        return {{}, AOS_ERROR_WRAP(ErrorEnum::eNotSupported)};
    }

    if (!newInstance) {
        return {nullptr, AOS_ERROR_WRAP(ErrorEnum::eNoMemory)};
    }

    if (auto err = newInstance->Init(); !err.IsNone()) {
        // Do not leave invalid instance in storage.
        if (auto rmErr = newInstance->Remove(); !rmErr.IsNone()) {
            LOG_ERR() << "Can't remove instance" << Log::Field(AOS_ERROR_WRAP(rmErr));
        }

        return {nullptr, err};
    }

    return newInstance;
}

RetWithError<bool> InstanceManager::SetSubjects(const Array<StaticString<cIDLen>>& subjects)
{
    if (auto err = mSubjects.Assign(subjects); !err.IsNone()) {
        return {false, AOS_ERROR_WRAP(err)};
    }

    for (const auto& instance : mActiveInstances) {
        if (!IsSubjectEnabled(*instance)) {
            return {true, ErrorEnum::eNone};
        }
    }

    for (const auto& instance : mCachedInstances) {
        if (IsSubjectEnabled(*instance) && instance->GetInfo().mState == InstanceStateEnum::eDisabled) {
            return {true, ErrorEnum::eNone};
        }
    }

    return {false, ErrorEnum::eNone};
}

bool InstanceManager::IsSubjectEnabled(const Instance& instance) const
{
    return !instance.GetInfo().mIsUnitSubject || mSubjects.Contains(instance.GetInfo().mInstanceIdent.mSubjectID);
}

bool InstanceManager::IsScheduled(const InstanceIdent& id)
{
    return FindScheduledInstance(id).Get() != nullptr;
}

Error InstanceManager::UpdateRunningInstances(const String& nodeID, const Array<InstanceStatus>& statuses)
{
    (void)mRunningInstances.RemoveIf([&nodeID](const InstanceStatus& status) { return status.mNodeID == nodeID; });
    (void)mPersistentComponents.RemoveIf([&nodeID](const InstanceStatus& status) { return status.mNodeID == nodeID; });

    Error firstErr;
    for (const auto& status : statuses) {
        if (auto err = SetStatus(status); !err.IsNone() && firstErr.IsNone()) {
            firstErr = err;
        }
    }

    return firstErr;
}

Error InstanceManager::SetStatus(const InstanceStatus& status)
{
    if (status.mPersistent) {
        return SetStatus(mPersistentComponents, status);
    }

    Error firstErr;
    if (auto err = SetStatus(mRunningInstances, status); !err.IsNone()) {
        firstErr = err;
    }

    if (auto instance = FindActiveInstance(static_cast<const InstanceIdent&>(status)); instance) {
        if (auto err = ApplyNodeStatus(*instance, status); !err.IsNone() && firstErr.IsNone()) {
            firstErr = err;
        }
    } else {
        LOG_WRN() << "Received node instance status for not active instance"
                  << Log::Field("instance", static_cast<const InstanceIdent&>(status));
    }

    return firstErr;
}

Error InstanceManager::ApplyNodeStatus(Instance& instance, const InstanceStatus& status) const
{
    if (instance.GetInfo().mNodeID != status.mNodeID || instance.GetInfo().mRuntimeID != status.mRuntimeID) {
        LOG_DBG() << "Skip node status for instance not scheduled on node"
                  << Log::Field("instance", static_cast<const InstanceIdent&>(status))
                  << Log::Field("nodeID", status.mNodeID) << Log::Field("runtimeID", status.mRuntimeID);

        return ErrorEnum::eNone;
    }

    if (auto err = instance.UpdateStatus(status); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error InstanceManager::ScheduleInstance(SharedPtr<Instance>& instance, NodeItf& node, const String& runtimeID)
{
    if (auto err = instance->Schedule(node, runtimeID); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto err = mScheduledInstances.EmplaceBack(instance); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

void InstanceManager::ScheduleInstance(SharedPtr<Instance>& instance, const Error& error)
{
    instance->SetError(error);

    if (auto err = mScheduledInstances.EmplaceBack(instance); !err.IsNone()) {
        LOG_ERR() << "Can't schedule instance" << Log::Field("instance", instance->GetInfo().mInstanceIdent)
                  << Log::Field(AOS_ERROR_WRAP(err));
    }
}

SharedPtr<Instance> InstanceManager::FindReadyInstance(const InstanceIdent& id)
{
    auto instance = FindScheduledInstance(id);
    if (instance) {
        return instance;
    }

    instance = FindActiveInstance(id);
    if (instance) {
        return instance;
    }

    instance = FindCachedInstance(id);
    if (instance) {
        return instance;
    }

    return nullptr;
}

SharedPtr<Instance> InstanceManager::FindReadyInstance(
    const String& itemID, const String& subjectID, const String& nodeID, const String& runtimeID, const String& version)
{
    auto instance = FindInstance(mScheduledInstances, itemID, subjectID, nodeID, runtimeID, version);
    if (instance) {
        return instance;
    }

    instance = FindInstance(mActiveInstances, itemID, subjectID, nodeID, runtimeID, version);
    if (instance) {
        return instance;
    }

    instance = FindInstance(mCachedInstances, itemID, subjectID, nodeID, runtimeID, version);
    if (instance) {
        return instance;
    }

    return nullptr;
}

uint64_t InstanceManager::FindIndexForNewInstance(
    const String& itemID, const String& subjectID, const String& version) const
{
    uint64_t schedInstance  = FindIndexForNewInstance(mScheduledInstances, itemID, subjectID, version);
    uint64_t activeInstance = FindIndexForNewInstance(mActiveInstances, itemID, subjectID, version);
    uint64_t cachedInstance = FindIndexForNewInstance(mCachedInstances, itemID, subjectID, version);

    return Max(schedInstance, activeInstance, cachedInstance);
}

UniquePtr<InstanceInfo> InstanceManager::CreateInfo(
    const InstanceIdent& id, const String& nodeID, const String& runtimeID, const RunInstanceRequest& request)
{
    auto info = MakeUnique<InstanceInfo>(mAllocator);
    if (!info) {
        LOG_ERR() << "Can't allocate instance info" << Log::Field(ErrorEnum::eNoMemory);

        return info;
    }

    info->mInstanceIdent      = id;
    info->mManifestDigest     = "";
    info->mNodeID             = nodeID;
    info->mPrevNodeID         = "";
    info->mRuntimeID          = runtimeID;
    info->mUID                = 0;
    info->mGID                = 0;
    info->mTimestamp          = Time::Now();
    info->mState              = InstanceStateEnum::eActive;
    info->mIsUnitSubject      = request.mSubjectInfo.mIsUnitSubject;
    info->mIndexDigest        = request.mIndexDigest;
    info->mOwnerID            = request.mOwnerID;
    info->mSubjectType        = request.mSubjectInfo.mSubjectType;
    info->mLabels             = request.mLabels;
    info->mPriority           = request.mPriority;
    info->mDisableRebalancing = !nodeID.IsEmpty();

    return info;
}

Error InstanceManager::UpdateFromRequest(Instance& instance, const RunInstanceRequest& request)
{
    const auto& info = instance.GetInfo();

    if (info.mIndexDigest == request.mIndexDigest && info.mPriority == request.mPriority) {
        return ErrorEnum::eNone;
    }

    LOG_DBG() << "Update instance from request" << Log::Field("instance", info.mInstanceIdent)
              << Log::Field("indexDigest", request.mIndexDigest) << Log::Field("priority", request.mPriority);

    instance.SetIndexDigest(request.mIndexDigest);
    instance.SetPriority(request.mPriority);

    if (auto err = mStorage->UpdateInstance(instance.GetInfo()); !err.IsNone()) {
        LOG_ERR() << "Can't update instance" << Log::Field("instance", instance.GetInfo().mInstanceIdent)
                  << Log::Field(err);

        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

SharedPtr<Instance> InstanceManager::FindInstance(const Array<SharedPtr<Instance>>& instances, const InstanceIdent& id)
{
    auto it = instances.FindIf(
        [&id](const SharedPtr<Instance>& instance) { return instance->GetInfo().mInstanceIdent == id; });

    return it != instances.end() ? *it : SharedPtr<Instance>();
}

SharedPtr<Instance> InstanceManager::FindInstance(const Array<SharedPtr<Instance>>& instances, const String& itemID,
    const String& subjectID, const String& nodeID, const String& runtimeID, const String& version)
{
    auto it
        = instances.FindIf([&itemID, &subjectID, &nodeID, &runtimeID, &version](const SharedPtr<Instance>& instance) {
              const auto& info = instance->GetInfo();
              return info.mInstanceIdent.mItemID == itemID && info.mInstanceIdent.mSubjectID == subjectID
                  && info.mNodeID == nodeID && info.mRuntimeID == runtimeID && info.mInstanceIdent.mVersion == version;
          });

    return it != instances.end() ? *it : SharedPtr<Instance>();
}

uint64_t InstanceManager::FindIndexForNewInstance(const Array<SharedPtr<Instance>>& instances, const String& itemID,
    const String& subjectID, const String& version) const
{
    uint64_t newIndex = 0;

    for (auto it = instances.begin(); it != instances.end(); ++it) {
        const auto& info = (*it)->GetInfo();
        if (info.mInstanceIdent.mItemID == itemID && info.mInstanceIdent.mSubjectID == subjectID
            && info.mInstanceIdent.mVersion == version) {
            newIndex = Max(newIndex, info.mInstanceIdent.mInstance + 1);
        }
    }

    return newIndex;
}

} // namespace aos::cm::launcher
