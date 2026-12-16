/*
 * Copyright (C) 2025 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/common/tools/logger.hpp>
#include <core/common/tools/semver.hpp>

#include "launcher.hpp"

namespace aos::sm::launcher {

namespace {

/***********************************************************************************************************************
 * Statics
 **********************************************************************************************************************/

bool IsDependencySatisfied(const oci::RuntimeDependency& dependency, const InstanceStatus& status)
{
    if (status.mType != dependency.mType || status.mItemID != dependency.mItemID
        || status.mState != InstanceStateEnum::eActive) {
        return false;
    }

    auto [match, err] = semver::MatchSemverRange(status.mVersion, dependency.mVersions, dependency.mAllowPrerelease);

    return err.IsNone() && match;
}

// The priority only orders the instances on CM, so the instance isn't restarted when only its priority is changed.
bool IsRestartRequired(const InstanceInfo& current, const InstanceInfo& desired)
{
    return static_cast<const InstanceIdent&>(current) != static_cast<const InstanceIdent&>(desired)
        || current.mManifestDigest != desired.mManifestDigest || current.mRuntimeID != desired.mRuntimeID
        || current.mOwnerID != desired.mOwnerID || current.mSubjectType != desired.mSubjectType
        || current.mUID != desired.mUID || current.mGID != desired.mGID || current.mStoragePath != desired.mStoragePath
        || current.mStatePath != desired.mStatePath || current.mEnvVars != desired.mEnvVars
        || current.mMonitoringParams != desired.mMonitoringParams || current.mPersistent != desired.mPersistent;
}

} // namespace

/***********************************************************************************************************************
 * Public
 **********************************************************************************************************************/

Error Launcher::Init(AllocatorItf& allocator, const Array<RuntimeItf*>& runtimes,
    imagemanager::ImageManagerItf& imageManager, common::imagemanager::ItemStatusProviderItf& itemStatusProvider,
    aos::statushandler::HandlerItf& statusHandler, aos::statushandler::ProviderItf& statusProvider, StorageItf& storage,
    oci::OCISpecItf& ociSpec, common::imagemanager::ItemInfoProviderItf& itemInfoProvider,
    cloudconnection::CloudConnectionItf& cloudConnection, networkmanager::NetworkManagerItf& networkManager,
    InstanceIDProviderItf& instanceIDProvider, resourcemanager::ResourceInfoProviderItf& resourceInfoProvider)
{
    LOG_DBG() << "Init launcher";

    mAllocator = &allocator;

    for (auto* runtime : runtimes) {
        if (auto err = mRuntimes.Set(runtime, ""); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    }

    mImageManager         = &imageManager;
    mItemStatusProvider   = &itemStatusProvider;
    mStorage              = &storage;
    mStatusHandler        = &statusHandler;
    mStatusProvider       = &statusProvider;
    mOCISpec              = &ociSpec;
    mItemInfoProvider     = &itemInfoProvider;
    mCloudConnection      = &cloudConnection;
    mNetworkManager       = &networkManager;
    mInstanceIDProvider   = &instanceIDProvider;
    mResourceInfoProvider = &resourceInfoProvider;

    return ErrorEnum::eNone;
}

Error Launcher::Start()
{
    LOG_DBG() << "Start launcher";

    for (auto& it : mRuntimes) {
        if (auto err = it.mFirst->Start(); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    }

    UniqueLock lock {mMutex};

    for (auto& it : mRuntimes) {
        RuntimeInfo runtimeInfo;

        if (auto err = it.mFirst->GetRuntimeInfo(runtimeInfo); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }

        if (auto err = it.mSecond.Assign(runtimeInfo.mRuntimeID); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }

        LOG_INF() << "Registered runtime" << Log::Field("runtimeID", runtimeInfo.mRuntimeID)
                  << Log::Field("type", runtimeInfo.mRuntimeType);
    }

    mIsRunning           = true;
    mInstallsCanceled    = false;
    mStopDependencyStart = false;

    if (auto err = mRebootThread.Run([this](void*) { RunRebootThread(); }); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    {
        LockGuard dependencyLock {mDependencyMutex};

        mDependencyThreadRunning = true;
        mDependenciesChanged     = false;
    }

    if (auto err = mDependencyThread.Run([this](void*) { RunDependencyThread(); }); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto err = mStatusProvider->SubscribeListener(*this); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    auto storedInstances = MakeUnique<InstanceInfoArray>(mAllocator);
    if (!storedInstances) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    if (auto err = mStorage->GetAllInstancesInfos(*storedInstances); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto err = InitInstances(*storedInstances); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    (void)lock.Unlock();

    // The configs of the stored instances are loaded by their start.
    for (const auto& instanceInfo : *storedInstances) {
        if (auto err = AddInstanceData(instanceInfo).mError; !err.IsNone()) {
            LOG_ERR() << "Failed to add instance data" << Log::Field("instance", instanceInfo)
                      << Log::Field(AOS_ERROR_WRAP(err));
        }
    }

    if (auto err = mCloudConnection->SubscribeListener(*this); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    // The offline time is set before the launch, so the offline TTL timer is started when the launch is finished.
    if (!mCloudConnection->IsConnected()) {
        OnDisconnect();
    }

    auto statuses = MakeUnique<InstanceStatusArray>(mAllocator);
    if (!statuses) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    if (auto err = RunInstances(*storedInstances, *statuses); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error Launcher::Stop()
{
    Error stopErr;

    if (auto err = mCloudConnection->UnsubscribeListener(*this); !err.IsNone()) {
        stopErr = AOS_ERROR_WRAP(err);
    }

    if (auto err = mStatusProvider->UnsubscribeListener(*this); !err.IsNone() && stopErr.IsNone()) {
        stopErr = AOS_ERROR_WRAP(err);
    }

    // Don't wait for the items being installed by the launch in progress.
    CancelInstalls();

    // The dependent instances aren't started while the instances are stopped.
    {
        LockGuard lock {mMutex};

        mStopDependencyStart = true;

        if (auto err = mCondVar.NotifyAll(); !err.IsNone() && stopErr.IsNone()) {
            stopErr = AOS_ERROR_WRAP(err);
        }
    }

    {
        LockGuard dependencyLock {mDependencyMutex};

        mDependencyThreadRunning = false;

        if (auto err = mDependencyCondVar.NotifyAll(); !err.IsNone() && stopErr.IsNone()) {
            stopErr = AOS_ERROR_WRAP(err);
        }
    }

    if (auto err = mDependencyThread.Join(); !err.IsNone() && stopErr.IsNone()) {
        stopErr = AOS_ERROR_WRAP(err);
    }

    {
        UniqueLock lock {mMutex};

        LOG_DBG() << "Stop launcher";

        if (auto err = mCondVar.Wait(lock, [this]() { return !mLaunchInProgress; }); !err.IsNone()) {
            LOG_ERR() << "Can't wait for launch finish" << Log::Field(AOS_ERROR_WRAP(err));
        }

        (void)lock.Unlock();

        auto err = mLaunchPool.Run();

        if (err.IsNone()) {
            StopAllInstances();
            StopAllNetworks();

            err = mLaunchPool.Shutdown();
        }

        if (!err.IsNone() && stopErr.IsNone()) {
            stopErr = AOS_ERROR_WRAP(err);
        }

        for (auto& it : mRuntimes) {
            err = it.mFirst->Stop();
            if (!err.IsNone() && stopErr.IsNone()) {
                stopErr = AOS_ERROR_WRAP(err);
            }
        }

        (void)lock.Lock();

        mIsRunning = false;

        if (auto notifyErr = mCondVar.NotifyAll(); !notifyErr.IsNone()) {
            LOG_ERR() << "Can't notify launcher" << Log::Field(AOS_ERROR_WRAP(notifyErr));
        }
    }

    if (auto err = mThread.Join(); !err.IsNone() && stopErr.IsNone()) {
        stopErr = AOS_ERROR_WRAP(err);
    }

    if (auto err = mRebootThread.Join(); !err.IsNone() && stopErr.IsNone()) {
        stopErr = AOS_ERROR_WRAP(err);
    }

    if (auto err = mOfflineTTLHandler.Stop(Timer::StopMode::WaitForCallbacks); !err.IsNone() && stopErr.IsNone()) {
        stopErr = AOS_ERROR_WRAP(err);
    }

    return stopErr;
}

Error Launcher::RunInstances(const Array<InstanceInfo>& instances, Array<InstanceStatus>& statuses)
{
    auto err = StartLaunch();
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    auto finishLaunch = DeferRelease(this, [&err](Launcher* self) {
        if (!err.IsNone()) {
            self->FinishLaunch();
        }
    });

    // Wait in case previous request is not yet finished
    if (auto joinErr = mThread.Join(); !joinErr.IsNone()) {
        LOG_ERR() << "Can't join launcher thread" << Log::Field(AOS_ERROR_WRAP(joinErr));
    }

    auto stop = MakeShared<StaticArray<InstanceIdent, cMaxNumInstances>>(mAllocator);
    if (!stop) {
        err = AOS_ERROR_WRAP(ErrorEnum::eNoMemory);

        return err;
    }

    auto start = MakeShared<InstanceInfoArray>(mAllocator, instances);
    if (!start) {
        err = AOS_ERROR_WRAP(ErrorEnum::eNoMemory);

        return err;
    }

    {
        LockGuard lock {mMutex};

        if (err = GetStopInstances(instances, *stop); !err.IsNone()) {
            return err;
        }

        if (err = GetRunInstancesStatuses(instances, *stop, statuses); !err.IsNone()) {
            return err;
        }
    }

    err = mThread.Run([this, stop, start](void*) {
        WaitDependencyStart();
        RunInstancesImpl(*stop, *start);
        FinishLaunch();
    });
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error Launcher::OnInstancesStatusesReceived(const Array<InstanceStatus>& statuses)
{
    Error err;

    {
        LockGuard lock {mMutex};

        LOG_DBG() << "Instances statuses received" << Log::Field("count", statuses.Size());

        for (const auto& status : statuses) {
            LOG_INF() << "Instance status received" << Log::Field("instance", status)
                      << Log::Field("runtimeID", status.mRuntimeID) << Log::Field("state", status.mState)
                      << Log::Field(status.mError);

            if (auto storeErr = HandleComponentStatus(status); err.IsNone() && !storeErr.IsNone()) {
                err = AOS_ERROR_WRAP(storeErr);
            }

            UpdateRuntimeStatus(status);
        }

        // On first start, the statuses are set by the node instances statuses when the start is finished.
        if (!mFirstStart) {
            for (const auto& status : statuses) {
                if (auto setErr = mStatusHandler->SetInstanceStatus(status); err.IsNone() && !setErr.IsNone()) {
                    err = AOS_ERROR_WRAP(setErr);
                }
            }
        }
    }

    {
        LockGuard lock {mSubscribersMutex};

        for (auto* subscriber : mSubscribers) {
            subscriber->OnInstancesStatusesChanged(statuses);
        }
    }

    return err;
}

Error Launcher::RebootRequired(const String& runtimeID)
{
    LockGuard lock {mMutex};

    LOG_DBG() << "Reboot required notification received" << Log::Field("runtimeID", runtimeID);

    if (mRebootQueue.Contains(runtimeID)) {
        return ErrorEnum::eNone;
    }

    if (auto err = mRebootQueue.EmplaceBack(runtimeID); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto err = mCondVar.NotifyAll(); !err.IsNone()) {
        LOG_ERR() << "Can't notify launcher" << Log::Field(AOS_ERROR_WRAP(err));
    }

    return ErrorEnum::eNone;
}

Error Launcher::GetInstancesStatuses(Array<InstanceStatus>& statuses)
{
    UniqueLock lock {mMutex};

    // The module start recovery may wait for the CM, which is connected by the modules that get the statuses: don't
    // wait for it. The instances being recovered aren't reported as failed, the statuses changed by the recovery are
    // sent when it is finished.
    if (auto err = mCondVar.Wait(lock, [this]() { return !mLaunchInProgress || mModuleStartRecovery; });
        !err.IsNone()) {
        LOG_ERR() << "Can't wait for launch finish" << Log::Field(AOS_ERROR_WRAP(err));
    }

    LOG_DBG() << "Get instances statuses" << Log::Field("count", mInstances.Size());

    statuses.Clear();

    for (const auto& instance : mInstances) {
        if (auto err = statuses.EmplaceBack(instance.mStatus); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    }

    return ErrorEnum::eNone;
}

Error Launcher::SubscribeListener(instancestatusprovider::ListenerItf& listener)
{
    LockGuard lock {mSubscribersMutex};

    LOG_DBG() << "Subscribe instance status listener";

    if (mSubscribers.Contains(&listener)) {
        return AOS_ERROR_WRAP(ErrorEnum::eAlreadyExist);
    }

    if (auto err = mSubscribers.EmplaceBack(&listener); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error Launcher::UnsubscribeListener(instancestatusprovider::ListenerItf& listener)
{
    LockGuard lock {mSubscribersMutex};

    LOG_DBG() << "Unsubscribe instance status listener";

    return mSubscribers.Remove(&listener) == 0 ? AOS_ERROR_WRAP(ErrorEnum::eNotFound) : ErrorEnum::eNone;
}

Error Launcher::GetInstanceMonitoringParams(const InstanceIdent& instanceIdent, InstanceMonitoringParams& params) const
{
    LockGuard lock {mMutex};

    LOG_DBG() << "Get instance monitoring params" << Log::Field("instance", instanceIdent);

    const auto* const instanceData = FindInstanceData(instanceIdent);
    if (!instanceData) {
        return AOS_ERROR_WRAP(Error(ErrorEnum::eNotFound, "instance not found"));
    }

    if (!instanceData->mInfo.mMonitoringParams.HasValue()) {
        return AOS_ERROR_WRAP(ErrorEnum::eNotSupported);
    }

    params = instanceData->mInfo.mMonitoringParams.GetValue();

    return ErrorEnum::eNone;
}

Error Launcher::GetInstanceMonitoringData(
    const InstanceIdent& instanceIdent, monitoring::InstanceMonitoringData& monitoringData)
{
    LockGuard lock {mMutex};

    const auto* const instanceData = FindInstanceData(instanceIdent);
    if (!instanceData) {
        return AOS_ERROR_WRAP(Error(ErrorEnum::eNotFound, "instance not found"));
    }

    if (auto* runtime = FindInstanceRuntime(instanceData->mStatus.mRuntimeID); runtime != nullptr) {
        if (auto err = runtime->GetInstanceMonitoringData(instanceIdent, monitoringData); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }

        monitoringData.mRuntimeID     = instanceData->mStatus.mRuntimeID;
        monitoringData.mInstanceIdent = instanceIdent;

        return ErrorEnum::eNone;
    }

    return AOS_ERROR_WRAP(Error(ErrorEnum::eNotFound, "Runtime not found"));
}

Error Launcher::GetRuntimesInfos(Array<RuntimeInfo>& runtimes) const
{
    LockGuard lock {mMutex};

    LOG_DBG() << "Get runtimes infos";

    for (const auto& runtime : mRuntimes) {
        if (auto err = runtimes.EmplaceBack(); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }

        if (auto err = runtime.mFirst->GetRuntimeInfo(runtimes.Back()); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    }

    return ErrorEnum::eNone;
}

/***********************************************************************************************************************
 * Private
 **********************************************************************************************************************/

void Launcher::OnConnect()
{
    LockGuard lock {mMutex};

    LOG_DBG() << "Cloud connected event";

    mOfflineTime.Reset();

    if (auto err = mOfflineTTLHandler.Stop(); !err.IsNone()) {
        LOG_ERR() << "Can't stop offline TTL handler" << Log::Field(AOS_ERROR_WRAP(err));
    }
}

void Launcher::OnDisconnect()
{
    LockGuard lock {mMutex};

    LOG_DBG() << "Cloud disconnected event";

    mOfflineTime = Time::Now();

    // The launch in progress changes the instances, the timer is started when it is finished.
    if (!mLaunchInProgress) {
        StartTTLTimer();
    }
}

Error Launcher::InitInstances(const Array<InstanceInfo>& instancesInfo)
{
    LOG_DBG() << "Init instances" << Log::Field("numInstances", instancesInfo.Size());

    for (auto& it : mRuntimes) {
        auto runtimeInstances = MakeUnique<InstanceInfoArray>(mAllocator);
        if (!runtimeInstances) {
            return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
        }

        for (const auto& instanceInfo : instancesInfo) {
            if (instanceInfo.mRuntimeID != it.mSecond) {
                continue;
            }

            if (auto err = runtimeInstances->PushBack(instanceInfo); !err.IsNone()) {
                LOG_ERR() << "Failed to add instance to runtime init list" << Log::Field("instance", instanceInfo)
                          << Log::Field(AOS_ERROR_WRAP(err));

                break;
            }
        }

        if (auto err = it.mFirst->InitInstances(*runtimeInstances); !err.IsNone()) {
            LOG_ERR() << "Failed to init instances" << Log::Field("runtimeID", it.mSecond)
                      << Log::Field(AOS_ERROR_WRAP(err));
        }
    }

    return ErrorEnum::eNone;
}

void Launcher::RunRebootThread()
{
    while (true) {
        StaticArray<RuntimeItf*, cMaxNumNodeRuntimes> runtimesToReboot;

        {
            UniqueLock lock {mMutex};

            if (auto err = mCondVar.Wait(lock,
                    [this]() {
                        return !mIsRunning
                            || (!mLaunchInProgress && !mDependencyStartInProgress && !mRebootQueue.IsEmpty());
                    });
                !err.IsNone()) {
                LOG_ERR() << "Can't wait for reboot request" << Log::Field(AOS_ERROR_WRAP(err));
            }

            if (!mIsRunning) {
                return;
            }

            for (const auto& runtimeID : mRebootQueue) {
                auto* runtime = mRuntimes.FindIf([&runtimeID](const auto& pair) { return pair.mSecond == runtimeID; });
                if (runtime == mRuntimes.end()) {
                    LOG_ERR() << "Runtime for reboot not found" << Log::Field("runtimeID", runtimeID);

                    continue;
                }

                if (auto err = runtimesToReboot.EmplaceBack(runtime->mFirst); !err.IsNone()) {
                    LOG_ERR() << "Failed to add runtime to reboot list" << Log::Field(AOS_ERROR_WRAP(err));
                }
            }

            mRebootQueue.Clear();
        }

        for (auto* runtime : runtimesToReboot) {
            if (auto err = runtime->Reboot(); !err.IsNone()) {
                LOG_ERR() << "Reboot runtime failed" << Log::Field(AOS_ERROR_WRAP(err));
            }
        }
    }
}

void Launcher::OnInstanceStatusChanged(const InstanceStatus& status)
{
    // The status handler is called under the launcher lock, so the dependent instances are started by the dependency
    // thread.
    (void)status;

    LockGuard dependencyLock {mDependencyMutex};

    mDependenciesChanged = true;

    if (auto err = mDependencyCondVar.NotifyAll(); !err.IsNone()) {
        LOG_ERR() << "Can't notify dependency thread" << Log::Field(AOS_ERROR_WRAP(err));
    }
}

void Launcher::RunDependencyThread()
{
    while (true) {
        {
            UniqueLock dependencyLock {mDependencyMutex};

            if (auto err = mDependencyCondVar.Wait(
                    dependencyLock, [this]() { return !mDependencyThreadRunning || mDependenciesChanged; });
                !err.IsNone()) {
                LOG_ERR() << "Can't wait for dependencies change" << Log::Field(AOS_ERROR_WRAP(err));
            }

            if (!mDependencyThreadRunning) {
                return;
            }

            mDependenciesChanged = false;
        }

        // The dependent instances are started when no launch is in progress: the launch started meanwhile waits for
        // them.
        {
            UniqueLock lock {mMutex};

            if (auto err = mCondVar.Wait(
                    lock, [this]() { return mStopDependencyStart || (!mLaunchInProgress && !mModuleStartRecovery); });
                !err.IsNone()) {
                LOG_ERR() << "Can't wait for launch finish" << Log::Field(AOS_ERROR_WRAP(err));

                continue;
            }

            if (mStopDependencyStart) {
                return;
            }

            mDependencyStartInProgress = true;
        }

        StartDependentInstances();

        LockGuard lock {mMutex};

        mDependencyStartInProgress = false;

        // The started instances may have the offline TTL.
        StartTTLTimer();

        if (auto err = mCondVar.NotifyAll(); !err.IsNone()) {
            LOG_ERR() << "Can't notify launcher" << Log::Field(AOS_ERROR_WRAP(err));
        }
    }
}

void Launcher::StartDependentInstances()
{
    auto dependentInstances = MakeUnique<StaticArray<InstanceData*, cMaxNumInstances>>(mAllocator);
    if (!dependentInstances) {
        LOG_ERR() << "Failed to allocate dependent instances" << Log::Field(ErrorEnum::eNoMemory);

        return;
    }

    {
        LockGuard lock {mMutex};

        for (auto& instance : mInstances) {
            if (instance.mStatus.mState == InstanceStateEnum::eDependency) {
                (void)dependentInstances->PushBack(&instance);
            }
        }
    }

    if (dependentInstances->IsEmpty()) {
        return;
    }

    LOG_DBG() << "Check dependent instances" << Log::Field("count", dependentInstances->Size());

    // The launch waits for the dependent instances start, so they are started in parallel by the launch pool.
    if (auto err = mLaunchPool.Run(); !err.IsNone()) {
        LOG_ERR() << "Can't start thread pool" << Log::Field(AOS_ERROR_WRAP(err));

        return;
    }

    bool changed = false;

    // The instance data isn't changed meanwhile as no launch is in progress.
    for (auto* instanceData : *dependentInstances) {
        auto [satisfied, err] = CheckDependencies(instanceData->mInfo);
        if (!err.IsNone()) {
            LOG_ERR() << "Failed to start instance" << Log::Field("instance", instanceData->mInfo)
                      << Log::Field(AOS_ERROR_WRAP(err));

            SetInstanceState(*instanceData, InstanceStateEnum::eFailed, AOS_ERROR_WRAP(err));
            changed = true;

            continue;
        }

        if (!satisfied) {
            continue;
        }

        LOG_INF() << "Instance dependencies satisfied" << Log::Field("instance", instanceData->mInfo);

        changed = true;

        auto runtime = FindInstanceRuntime(instanceData->mInfo.mRuntimeID);
        if (runtime == nullptr) {
            SetInstanceState(*instanceData, InstanceStateEnum::eFailed,
                AOS_ERROR_WRAP(Error(ErrorEnum::eNotFound, "runtime not found")));

            continue;
        }

        if (err = mLaunchPool.AddTask([this, runtime, instanceData](void*) {
                if (auto launchErr = LaunchInstance(runtime, *instanceData); !launchErr.IsNone()) {
                    SetInstanceState(*instanceData, InstanceStateEnum::eFailed, launchErr);
                }
            });
            !err.IsNone()) {
            LOG_ERR() << "Failed to start instance" << Log::Field("instance", instanceData->mInfo)
                      << Log::Field(AOS_ERROR_WRAP(err));

            SetInstanceState(*instanceData, InstanceStateEnum::eFailed, AOS_ERROR_WRAP(err));
        }
    }

    if (auto err = mLaunchPool.Wait(); !err.IsNone()) {
        LOG_ERR() << "Thread pool wait failed" << Log::Field(AOS_ERROR_WRAP(err));
    }

    if (auto err = mLaunchPool.Shutdown(); !err.IsNone()) {
        LOG_ERR() << "Thread pool shutdown failed" << Log::Field(AOS_ERROR_WRAP(err));
    }

    if (changed) {
        LockGuard lock {mMutex};

        SetNodeInstancesStatuses();
    }
}

RetWithError<bool> Launcher::CheckDependencies(const InstanceInfo& instance)
{
    // The instances are started in parallel: the checks are serialized to keep one statuses buffer at once.
    LockGuard checkLock {mDependencyCheckMutex};

    auto itemConfig  = MakeUnique<oci::ItemConfig>(mAllocator);
    auto imageConfig = MakeUnique<oci::ImageConfig>(mAllocator);

    if (!itemConfig || !imageConfig) {
        return {false, AOS_ERROR_WRAP(ErrorEnum::eNoMemory)};
    }

    if (auto err = LoadInstanceConfigs(instance, *itemConfig, *imageConfig); !err.IsNone()) {
        return {false, AOS_ERROR_WRAP(err)};
    }

    if (itemConfig->mRuntimesDeps.IsEmpty()) {
        return {true, ErrorEnum::eNone};
    }

    auto statuses = MakeUnique<InstanceStatusArray>(mAllocator);
    if (!statuses) {
        return {false, AOS_ERROR_WRAP(ErrorEnum::eNoMemory)};
    }

    if (auto err = mStatusProvider->GetAllInstancesStatuses(*statuses); !err.IsNone()) {
        return {false, AOS_ERROR_WRAP(err)};
    }

    for (const auto& dependency : itemConfig->mRuntimesDeps) {
        // Health checks and one-shot completion aren't reported by instances yet.
        if (dependency.mCondition == oci::DependencyConditionEnum::eCompleted) {
            return {false, AOS_ERROR_WRAP(Error(ErrorEnum::eNotSupported, "completed dependency condition"))};
        }

        auto satisfied = statuses->FindIf([&dependency](const InstanceStatus& status) {
            return IsDependencySatisfied(dependency, status);
        }) != statuses->end();

        if (!satisfied) {
            LOG_DBG() << "Dependency not satisfied" << Log::Field("instance", instance)
                      << Log::Field("dependencyType", dependency.mType) << Log::Field("dependency", dependency.mItemID)
                      << Log::Field("versions", dependency.mVersions) << Log::Field("condition", dependency.mCondition);

            return {false, ErrorEnum::eNone};
        }
    }

    return {true, ErrorEnum::eNone};
}

void Launcher::HandleOfflineTTLs()
{
    UniqueLock lock {mMutex};

    LOG_DBG() << "Start offline TTL handler";

    if (auto err
        = mCondVar.Wait(lock, [this]() { return !mIsRunning || (!mLaunchInProgress && !mDependencyStartInProgress); });
        !err.IsNone()) {
        LOG_ERR() << "Can't wait for launch finish" << Log::Field(AOS_ERROR_WRAP(err));
    }

    if (!mIsRunning || !mOfflineTime.HasValue()) {
        return;
    }

    mLaunchInProgress = true;

    StopExpiredInstances(lock);

    mLaunchInProgress = false;

    if (auto err = mCondVar.NotifyAll(); !err.IsNone()) {
        LOG_ERR() << "Can't notify launcher" << Log::Field(AOS_ERROR_WRAP(err));
    }

    StartTTLTimer();
}

Optional<Duration> Launcher::GetMinOfflineTTL() const
{
    Optional<Duration> earliest;

    for (const auto& instance : mInstances) {
        if (!instance.mOfflineTTL
            || (instance.mStatus.mState != InstanceStateEnum::eActive
                && instance.mStatus.mState != InstanceStateEnum::eActivating)) {
            continue;
        }

        if (!earliest.HasValue()) {
            earliest = instance.mOfflineTTL;

            continue;
        }

        earliest = Min(*earliest, instance.mOfflineTTL);
    }

    return earliest;
}

void Launcher::StartTTLTimer()
{
    if (!mOfflineTime.HasValue()) {
        return;
    }

    auto earliestDeadline = GetMinOfflineTTL();
    if (!earliestDeadline.HasValue()) {
        return;
    }

    const auto deadline  = mOfflineTime->Add(*earliestDeadline);
    const auto now       = Time::Now();
    const auto remaining = deadline > now ? deadline.Sub(now) : Time::cMilliseconds;

    if (auto err = mOfflineTTLHandler.Start(remaining, [this](void*) { HandleOfflineTTLs(); }); !err.IsNone()) {
        LOG_ERR() << "Can't start offline TTL handler" << Log::Field(AOS_ERROR_WRAP(err));
    }
}

void Launcher::StopExpiredInstances(UniqueLock<Mutex>& lock)
{
    if (auto err = mOfflineTTLPool.Run(); !err.IsNone()) {
        LOG_ERR() << "Can't start offline TTL thread pool" << Log::Field(AOS_ERROR_WRAP(err));
        return;
    }

    for (auto& instance : mInstances) {
        if ((instance.mStatus.mState != InstanceStateEnum::eActive
                && instance.mStatus.mState != InstanceStateEnum::eActivating)
            || !instance.mOfflineTTL || mOfflineTime->Add(instance.mOfflineTTL) > Time::Now()) {
            continue;
        }

        auto* runtime = FindInstanceRuntime(instance.mStatus.mRuntimeID);
        if (!runtime) {
            LOG_ERR() << "Runtime not found for expired TTL instance" << Log::Field("instance", instance.mInfo);
            continue;
        }

        if (auto err = mOfflineTTLPool.AddTask([runtime, &instance](void*) {
                if (auto err = runtime->StopInstance(instance.mInfo, instance.mStatus); !err.IsNone()) {
                    LOG_ERR() << "Failed to stop instance after offline TTL expired"
                              << Log::Field("instance", instance.mInfo)
                              << Log::Field("offlineTTL", instance.mOfflineTTL) << Log::Field(AOS_ERROR_WRAP(err));
                }
            });
            !err.IsNone()) {
            LOG_ERR() << "Failed to schedule stop for expired TTL instance" << Log::Field("instance", instance.mInfo)
                      << Log::Field(AOS_ERROR_WRAP(err));
        }
    }

    (void)lock.Unlock();

    if (auto err = mOfflineTTLPool.Shutdown(); !err.IsNone()) {
        LOG_ERR() << "Offline TTL thread pool shutdown failed" << Log::Field(AOS_ERROR_WRAP(err));
    }

    (void)lock.Lock();
}

void Launcher::SetNodeInstancesStatuses()
{
    LOG_INF() << "Set node instances statuses" << Log::Field("count", mInstances.Size());

    auto statuses = MakeUnique<InstanceStatusArray>(mAllocator);
    if (!statuses) {
        LOG_ERR() << "Failed to allocate instance statuses" << Log::Field(ErrorEnum::eNoMemory);

        return;
    }

    for (const auto& instance : mInstances) {
        LOG_INF() << "Node instance status" << Log::Field("instance", instance.mInfo)
                  << Log::Field("runtimeID", instance.mInfo.mRuntimeID) << Log::Field("state", instance.mStatus.mState)
                  << Log::Field(instance.mStatus.mError);

        if (auto err = statuses->EmplaceBack(instance.mStatus); !err.IsNone()) {
            LOG_ERR() << "Failed to add instance status to list" << Log::Field("instance", instance.mInfo)
                      << Log::Field(AOS_ERROR_WRAP(err));
        }
    }

    // Empty node ID means the local node.
    if (auto err = mStatusHandler->SetNodeInstancesStatuses("", *statuses); !err.IsNone()) {
        LOG_ERR() << "Failed to set node instances statuses" << Log::Field(err);
    }
}

void Launcher::UpdateRuntimeStatus(const InstanceStatus& status)
{
    // Node instances statuses are taken from the instances data, so they must keep the state reported by the runtime.
    auto instance = mInstances.FindIf([&status](const InstanceData& instance) {
        return static_cast<const InstanceIdent&>(instance.mInfo) == static_cast<const InstanceIdent&>(status);
    });
    if (instance == mInstances.end()) {
        return;
    }

    instance->mStatus.mState = status.mState;
    instance->mStatus.mError = status.mError;
}

Error Launcher::HandleComponentStatus(const aos::InstanceStatus& status)
{
    if (status.mType != UpdateItemTypeEnum::eComponent) {
        return ErrorEnum::eNone;
    }

    if (status.mState == InstanceStateEnum::eInactive) {
        return mStorage->RemoveInstanceInfo(status);
    }

    if (!status.mPersistent) {
        return ErrorEnum::eNone;
    }

    if (mInstances.ContainsIf([&status](const auto& instance) {
            return static_cast<const InstanceIdent&>(instance.mStatus) == static_cast<const InstanceIdent&>(status);
        })) {
        return ErrorEnum::eNone;
    }

    auto instanceInfo = MakeUnique<InstanceInfo>(mAllocator);
    if (!instanceInfo) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    static_cast<InstanceIdent&>(*instanceInfo)
        = status; // NOSONAR cpp:S5912 - intentional copy of InstanceIdent base only
    instanceInfo->mRuntimeID      = status.mRuntimeID;
    instanceInfo->mManifestDigest = status.mManifestDigest;
    instanceInfo->mPersistent     = status.mPersistent;

    if (auto err = mStorage->UpdateInstanceInfo(*instanceInfo); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error Launcher::LoadInstanceData(InstanceData& instanceData)
{
    auto itemConfig = MakeUnique<oci::ItemConfig>(mAllocator);
    if (!itemConfig) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    auto imageConfig = MakeUnique<oci::ImageConfig>(mAllocator);
    if (!imageConfig) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    if (auto err = LoadInstanceConfigs(instanceData.mInfo, *itemConfig, *imageConfig); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    instanceData.mOfflineTTL      = itemConfig->mOfflineTTL;
    instanceData.mHasDependencies = !itemConfig->mRuntimesDeps.IsEmpty();
    instanceData.mConfigsLoaded   = true;

    return ErrorEnum::eNone;
}

Error Launcher::GetStopInstances(const Array<InstanceInfo>& instances, Array<InstanceIdent>& stopInstances) const
{
    for (const auto& instance : mInstances) {
        // Persistent instances are managed by their runtimes: they are kept when they aren't in the desired set.
        if (instance.mInfo.mPersistent) {
            continue;
        }

        if (instances.ContainsIf([&instance](const InstanceInfo& info) {
                return static_cast<const InstanceIdent&>(info) == static_cast<const InstanceIdent&>(instance.mInfo);
            })) {
            continue;
        }

        if (auto err = stopInstances.EmplaceBack(static_cast<const InstanceIdent&>(instance.mInfo)); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    }

    return ErrorEnum::eNone;
}

Error Launcher::GetRunInstancesStatuses(const Array<InstanceInfo>& instances, const Array<InstanceIdent>& stopInstances,
    Array<InstanceStatus>& statuses) const
{
    statuses.Clear();

    // Instances that are kept: unchanged instances keep their status, modified ones are restarted.
    for (const auto& instance : mInstances) {
        if (stopInstances.Contains(static_cast<const InstanceIdent&>(instance.mInfo))) {
            continue;
        }

        if (auto err = statuses.EmplaceBack(instance.mStatus); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }

        auto info = instances.FindIf([&instance](const InstanceInfo& info) {
            return static_cast<const InstanceIdent&>(info) == static_cast<const InstanceIdent&>(instance.mInfo);
        });
        if (info == instances.end() || !IsRestartRequired(instance.mInfo, *info)) {
            continue;
        }

        auto& status           = statuses.Back();
        status.mRuntimeID      = info->mRuntimeID;
        status.mManifestDigest = info->mManifestDigest;
        status.mPersistent     = info->mPersistent;
        status.mState          = InstanceStateEnum::eActivating;
        status.mError          = ErrorEnum::eNone;
    }

    // New instances.
    for (const auto& info : instances) {
        if (FindInstanceData(info)) {
            continue;
        }

        // The instance that doesn't fit the instances list isn't added by the launch.
        if (auto err = statuses.EmplaceBack(); !err.IsNone()) {
            LOG_ERR() << "Can't add initial instance status" << Log::Field("instance", info)
                      << Log::Field(AOS_ERROR_WRAP(err));

            break;
        }

        auto& status = statuses.Back();

        static_cast<InstanceIdent&>(status) = info; // NOSONAR cpp:S5912 - intentional copy of InstanceIdent base only
        status.mRuntimeID                   = info.mRuntimeID;
        status.mManifestDigest              = info.mManifestDigest;
        status.mPersistent                  = info.mPersistent;
        status.mState                       = InstanceStateEnum::eActivating;
    }

    return ErrorEnum::eNone;
}

void Launcher::RunInstancesImpl(Array<InstanceIdent>& stopInstances, const Array<InstanceInfo>& startInstances)
{
    LOG_INF() << "[profiling] Run instances begin" << Log::Field("stopCount", stopInstances.Size())
              << Log::Field("startCount", startInstances.Size());

    // The status handler gets the node instances statuses after each launch: on module start, the modules started
    // after the launcher get them from the status handler once the launch is finished.
    auto sendStatus = DeferRelease(&mInstances, [this](Array<InstanceData>*) {
        LockGuard lock {mMutex};

        SetNodeInstancesStatuses();

        mFirstStart = false;
    });

    // The buffers are allocated before the thread pool is started, so an allocation failure doesn't leave it running.
    auto removeItems = MakeUnique<StaticArray<UpdateItemInfo, cMaxNumUpdateItems>>(mAllocator);
    if (!removeItems) {
        LOG_ERR() << "Failed to allocate remove update items" << Log::Field(ErrorEnum::eNoMemory);

        return;
    }

    auto installItems = MakeUnique<StaticArray<InstallItem, cMaxNumUpdateItems>>(mAllocator);
    if (!installItems) {
        LOG_ERR() << "Failed to allocate install items" << Log::Field(ErrorEnum::eNoMemory);

        return;
    }

    // An item is recovered at most once per request, so the recovered items are shared by the prepare and start stages.
    auto recoveredItems = MakeUnique<StaticArray<InstallItem, cMaxNumUpdateItems>>(mAllocator);
    if (!recoveredItems) {
        LOG_ERR() << "Failed to allocate recovered items" << Log::Field(ErrorEnum::eNoMemory);

        return;
    }

    auto processedInstances = MakeUnique<StaticArray<InstanceIdent, cMaxNumInstances>>(mAllocator);
    if (!processedInstances) {
        LOG_ERR() << "Failed to allocate processed instances" << Log::Field(ErrorEnum::eNoMemory);

        return;
    }

    if (auto err = mLaunchPool.Run(); !err.IsNone()) {
        LOG_ERR() << "Can't start thread pool" << Log::Field(AOS_ERROR_WRAP(err));

        return;
    }

    if (auto err = AppendInstancesWithModifiedParams(startInstances, stopInstances); !err.IsNone()) {
        LOG_ERR() << "Failed to append instances with modified params to stop list" << Log::Field(AOS_ERROR_WRAP(err));
    }

    if (!mFirstStart) {
        GetRemoveUpdateItems(stopInstances, startInstances, *removeItems);
    }

    StopInstances(stopInstances);
    StopNetworks(stopInstances);
    RemoveInstances(stopInstances);

    if (!mFirstStart) {
        LOG_INF() << "[profiling] Install items begin" << Log::Field("removeCount", removeItems->Size())
                  << Log::Field("installCount", startInstances.Size());

        RemoveUpdateItems(*removeItems);
        InstallUpdateItems(startInstances, *installItems);

        LOG_INF() << "[profiling] Install items end";

        PrepareInstances(startInstances, *installItems, *processedInstances);
        RecoverItems(*processedInstances, *recoveredItems, &Launcher::AddPrepareInstanceTask);
    }

    StartNetworks(startInstances);

    processedInstances->Clear();

    StartInstances(startInstances, *processedInstances);

    // On module start, the recovery may wait for the CM, which needs the modules started after the launcher: they get
    // the statuses while the recovery is in progress.
    if (mFirstStart) {
        LockGuard lock {mMutex};

        if (mInstances.FindIf([](const InstanceData& instance) { return instance.mBrokenItem; }) != mInstances.end()) {
            mModuleStartRecovery = true;

            SetNodeInstancesStatuses();

            if (auto err = mCondVar.NotifyAll(); !err.IsNone()) {
                LOG_ERR() << "Can't notify launcher" << Log::Field(AOS_ERROR_WRAP(err));
            }
        }
    }

    RecoverItems(*processedInstances, *recoveredItems, &Launcher::AddStartInstanceTask);

    if (auto err = mLaunchPool.Shutdown(); !err.IsNone()) {
        LOG_ERR() << "Thread pool shutdown failed" << Log::Field(AOS_ERROR_WRAP(err));
    }

    LOG_INF() << "[profiling] Run instances end";
}

void Launcher::StopInstances(const Array<InstanceIdent>& stopInstances)
{
    LOG_INF() << "[profiling] Stop instances begin" << Log::Field("count", stopInstances.Size());

    for (const auto& instance : stopInstances) {
        auto instanceData = FindInstanceData(instance);
        if (!instanceData) {
            LOG_ERR() << "Failed to stop instance" << Log::Field("instance", instance)
                      << Log::Field(AOS_ERROR_WRAP(Error(ErrorEnum::eNotFound, "instance data not found")));

            continue;
        }

        if (auto err = AddStopInstanceTask(*instanceData); !err.IsNone()) {
            LOG_ERR() << "Failed to stop instance" << Log::Field("instance", instance) << Log::Field(err);

            SetInstanceState(*instanceData, InstanceStateEnum::eFailed, AOS_ERROR_WRAP(err));
        }
    }

    if (auto err = mLaunchPool.Wait(); !err.IsNone()) {
        LOG_ERR() << "Thread pool wait failed" << Log::Field(AOS_ERROR_WRAP(err));
    }

    LOG_INF() << "[profiling] Stop instances end";
}

Error Launcher::AddStopInstanceTask(InstanceData& instanceData)
{
    auto runtime = FindInstanceRuntime(instanceData.mStatus.mRuntimeID);
    if (runtime == nullptr) {
        return AOS_ERROR_WRAP(Error(ErrorEnum::eNotFound, "runtime not found"));
    }

    if (auto err = mLaunchPool.AddTask([this, runtime, &instanceData](void*) {
            if (auto err = StopInstance(runtime, instanceData); !err.IsNone()) {
                LOG_ERR() << "Failed to stop instance" << Log::Field("instance", instanceData.mInfo)
                          << Log::Field(AOS_ERROR_WRAP(err));

                SetInstanceState(instanceData, InstanceStateEnum::eFailed, AOS_ERROR_WRAP(err));

                return;
            }

            SetInstanceState(instanceData, InstanceStateEnum::eInactive);
        });
        !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error Launcher::StopInstance(aos::sm::launcher::RuntimeItf* runtime, InstanceData& instanceData) const
{
    LOG_INF() << "Stop instance" << Log::Field("instance", instanceData.mInfo)
              << Log::Field("runtimeID", instanceData.mInfo.mRuntimeID);

    if (auto err = runtime->StopInstance(instanceData.mInfo, instanceData.mStatus);
        !err.IsNone() && !err.Is(ErrorEnum::eNotFound)) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

void Launcher::StopAllInstances()
{
    LOG_INF() << "[profiling] Stop all instances begin" << Log::Field("count", mInstances.Size());

    for (auto& instance : mInstances) {
        if (instance.mInfo.mType != UpdateItemTypeEnum::eService) {
            continue;
        }

        if (auto err = AddStopInstanceTask(instance); !err.IsNone()) {
            LOG_ERR() << "Failed to stop instance" << Log::Field("instance", instance.mInfo) << Log::Field(err);

            SetInstanceState(instance, InstanceStateEnum::eFailed, AOS_ERROR_WRAP(err));
        }
    }

    if (auto err = mLaunchPool.Wait(); !err.IsNone()) {
        LOG_ERR() << "Thread pool wait failed" << Log::Field(AOS_ERROR_WRAP(err));
    }

    LOG_INF() << "[profiling] Stop all instances end";
}

void Launcher::StopAllNetworks()
{
    LOG_INF() << "[profiling] Stop all networks begin" << Log::Field("count", mInstances.Size());

    auto errBegin = mNetworkManager->BeginBatch();
    if (!errBegin.IsNone()) {
        LOG_ERR() << "Failed to begin network batch" << Log::Field(AOS_ERROR_WRAP(errBegin));
    }

    for (auto& instance : mInstances) {
        if (instance.mInfo.mType != UpdateItemTypeEnum::eService) {
            continue;
        }

        if (auto err = AddStopNetworkTask(instance); !err.IsNone()) {
            LOG_ERR() << "Failed to stop network" << Log::Field("instance", instance.mInfo) << Log::Field(err);

            SetInstanceState(instance, InstanceStateEnum::eFailed, AOS_ERROR_WRAP(err));
        }
    }

    if (auto err = mLaunchPool.Wait(); !err.IsNone()) {
        LOG_ERR() << "Thread pool wait failed" << Log::Field(AOS_ERROR_WRAP(err));
    }

    if (errBegin.IsNone()) {
        auto failedIDs = MakeUnique<StaticArray<StaticString<cIDLen>, cMaxNumInstances>>(mAllocator);
        if (!failedIDs) {
            LOG_ERR() << "Failed to allocate failed network IDs" << Log::Field(ErrorEnum::eNoMemory);

            return;
        }

        if (auto err = mNetworkManager->FlushBatch(*failedIDs); !err.IsNone()) {
            LOG_ERR() << "Can't flush network batch" << Log::Field(AOS_ERROR_WRAP(err));
        }

        if (!failedIDs->IsEmpty()) {
            LOG_WRN() << "Network stop batch partially failed" << Log::Field("count", failedIDs->Size());
        }
    }

    LOG_INF() << "[profiling] Stop all networks end";
}

Error Launcher::PrepareInstance(InstanceData& instanceData)
{
    LOG_DBG() << "Prepare instance" << Log::Field("instance", instanceData.mInfo);

    if (auto err = mStorage->UpdateInstanceInfo(instanceData.mInfo); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (instanceData.mInfo.mType != UpdateItemTypeEnum::eService) {
        return ErrorEnum::eNone;
    }

    auto itemConfig = MakeUnique<oci::ItemConfig>(mAllocator);
    if (!itemConfig) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    auto imageConfig = MakeUnique<oci::ImageConfig>(mAllocator);
    if (!imageConfig) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    // The broken content is recovered by RecoverItems once per item after all instances are prepared.
    if (auto err = LoadInstanceConfigs(instanceData.mInfo, *itemConfig, *imageConfig); !err.IsNone()) {
        return err;
    }

    instanceData.mOfflineTTL      = itemConfig->mOfflineTTL;
    instanceData.mHasDependencies = !itemConfig->mRuntimesDeps.IsEmpty();
    instanceData.mConfigsLoaded   = true;

    if (auto err = CreateNetwork(instanceData, *itemConfig, *imageConfig); !err.IsNone()) {
        return err;
    }

    return ErrorEnum::eNone;
}

void Launcher::PrepareInstances(const Array<InstanceInfo>& startInstances, const Array<InstallItem>& installItems,
    Array<InstanceIdent>& preparedInstances)
{
    LOG_INF() << "[profiling] Prepare instances begin" << Log::Field("count", startInstances.Size());

    for (const auto& instance : startInstances) {
        auto instanceData = FindInstanceData(instance);
        // The running instance whose configs failed to load on module start is prepared again to load them.
        auto existingInstance = instanceData && instanceData->mStatus.mState != InstanceStateEnum::eFailed
            && (instanceData->mInfo.mType != UpdateItemTypeEnum::eService || instanceData->mConfigsLoaded);
        Error err;

        if (!instanceData) {
            Tie(instanceData, err) = AddInstanceData(instance);
            if (!err.IsNone()) {
                LOG_ERR() << "Failed to add instance data" << Log::Field("instance", instance)
                          << Log::Field(AOS_ERROR_WRAP(err));

                continue;
            }
        } else {
            // The instance running before the request keeps running, so its dependencies aren't checked again.
            {
                LockGuard lock {mMutex};

                instanceData->mWasActive = instanceData->mStatus.mState == InstanceStateEnum::eActive;
            }

            SetInstanceState(*instanceData, InstanceStateEnum::eInactive);
        }

        auto installItem = installItems.FindIf([&instance](const auto& item) {
            return item.mID == instance.mItemID && item.mVersion == instance.mVersion;
        });
        if (installItem != installItems.end()) {
            err = installItem->mError;
        }

        // The instance which is already running doesn't use the item being installed, so it keeps running.
        if (existingInstance) {
            if (!err.IsNone()) {
                LOG_WRN() << "Item install failed, keep running instance" << Log::Field("instance", instance)
                          << Log::Field(err);
            }

            continue;
        }

        if (!err.IsNone()) {
            SetInstanceState(*instanceData, InstanceStateEnum::eFailed, err);

            continue;
        }

        if (err = AddPrepareInstanceTask(*instanceData); !err.IsNone()) {
            LOG_ERR() << "Failed to prepare instance" << Log::Field("instance", instance)
                      << Log::Field(AOS_ERROR_WRAP(err));

            SetInstanceState(*instanceData, InstanceStateEnum::eFailed, AOS_ERROR_WRAP(err));

            continue;
        }

        if (err = preparedInstances.PushBack(static_cast<const InstanceIdent&>(instance)); !err.IsNone()) {
            LOG_ERR() << "Failed to add prepared instance" << Log::Field("instance", instance)
                      << Log::Field(AOS_ERROR_WRAP(err));
        }
    }

    if (auto err = mLaunchPool.Wait(); !err.IsNone()) {
        LOG_ERR() << "Thread pool wait failed" << Log::Field(AOS_ERROR_WRAP(err));
    }

    LOG_INF() << "[profiling] Prepare instances end";
}

Error Launcher::AddPrepareInstanceTask(InstanceData& instanceData)
{
    if (auto err = mLaunchPool.AddTask([this, &instanceData](void*) {
            // The instance which failed the previous prepare is prepared again after its item is recovered.
            SetInstanceState(instanceData, InstanceStateEnum::eInactive);

            if (auto err = PrepareInstance(instanceData); !err.IsNone()) {
                LOG_ERR() << "Failed to prepare instance" << Log::Field("instance", instanceData.mInfo)
                          << Log::Field(AOS_ERROR_WRAP(err));

                ScheduleRecoveryOrFail(instanceData, AOS_ERROR_WRAP(err));
            }
        });
        !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error Launcher::AddStartNetworkTask(InstanceData& instanceData)
{
    if (auto err = mLaunchPool.AddTask([this, &instanceData](void*) {
            if (auto err = mNetworkManager->StartInstanceNetwork(instanceData.mInstanceID, instanceData.mInfo.mOwnerID);
                !err.IsNone() && !err.Is(ErrorEnum::eAlreadyExist)) {
                LOG_ERR() << "Failed to start network" << Log::Field("instance", instanceData.mInfo)
                          << Log::Field(AOS_ERROR_WRAP(err));

                SetInstanceState(instanceData, InstanceStateEnum::eFailed, AOS_ERROR_WRAP(err));
            }
        });
        !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

void Launcher::StartNetworks(const Array<InstanceInfo>& startInstances)
{
    LOG_INF() << "[profiling] Start networks begin" << Log::Field("count", startInstances.Size());

    auto errBegin = mNetworkManager->BeginBatch();
    if (!errBegin.IsNone()) {
        LOG_ERR() << "Failed to begin network batch" << Log::Field(AOS_ERROR_WRAP(errBegin));
    }

    for (const auto& instance : startInstances) {
        auto instanceData = FindInstanceData(instance);
        if (!instanceData) {
            LOG_ERR() << "Failed to start network" << Log::Field("instance", instance)
                      << Log::Field(AOS_ERROR_WRAP(Error(ErrorEnum::eNotFound, "instance data not found")));

            continue;
        }

        if (instanceData->mInfo.mType != UpdateItemTypeEnum::eService) {
            continue;
        }

        if (instanceData->mStatus.mState != InstanceStateEnum::eInactive) {
            LOG_ERR() << "Failed to start network" << Log::Field("instance", instance)
                      << Log::Field(AOS_ERROR_WRAP(Error(ErrorEnum::eWrongState, "instance not inactive")));

            continue;
        }

        if (auto err = AddStartNetworkTask(*instanceData); !err.IsNone()) {
            LOG_ERR() << "Failed to start network" << Log::Field("instance", instanceData->mInfo)
                      << Log::Field(AOS_ERROR_WRAP(err));

            SetInstanceState(*instanceData, InstanceStateEnum::eFailed, AOS_ERROR_WRAP(err));
        }
    }

    if (auto err = mLaunchPool.Wait(); !err.IsNone()) {
        LOG_ERR() << "Thread pool wait failed" << Log::Field(AOS_ERROR_WRAP(err));
    }

    if (errBegin.IsNone()) {
        auto failedIDs = MakeUnique<StaticArray<StaticString<cIDLen>, cMaxNumInstances>>(mAllocator);
        if (!failedIDs) {
            LOG_ERR() << "Failed to allocate failed network IDs" << Log::Field(ErrorEnum::eNoMemory);

            return;
        }

        if (auto err = mNetworkManager->FlushBatch(*failedIDs); !err.IsNone()) {
            LOG_ERR() << "Can't flush network batch" << Log::Field(AOS_ERROR_WRAP(err));
        }

        for (const auto& failedID : *failedIDs) {
            auto instanceData = FindInstanceDataByID(failedID);
            if (!instanceData) {
                continue;
            }

            SetInstanceState(*instanceData, InstanceStateEnum::eFailed,
                AOS_ERROR_WRAP(Error(ErrorEnum::eFailed, "network batch apply failed")));

            if (auto err
                = mNetworkManager->StopInstanceNetwork(instanceData->mInstanceID, instanceData->mInfo.mOwnerID);
                !err.IsNone() && !err.Is(ErrorEnum::eNotFound)) {
                LOG_ERR() << "Failed to stop network" << Log::Field("instance", instanceData->mInfo)
                          << Log::Field(AOS_ERROR_WRAP(err));
            }
        }
    }

    LOG_INF() << "[profiling] Start networks end";
}

Error Launcher::AddStopNetworkTask(InstanceData& instanceData)
{
    if (auto err = mLaunchPool.AddTask([this, &instanceData](void*) {
            if (auto err = mNetworkManager->StopInstanceNetwork(instanceData.mInstanceID, instanceData.mInfo.mOwnerID);
                !err.IsNone() && !err.Is(ErrorEnum::eNotFound)) {
                LOG_ERR() << "Failed to stop network" << Log::Field("instance", instanceData.mInfo)
                          << Log::Field(AOS_ERROR_WRAP(err));

                SetInstanceState(instanceData, InstanceStateEnum::eFailed, AOS_ERROR_WRAP(err));
            }
        });
        !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

void Launcher::StopNetworks(const Array<InstanceIdent>& stopInstances)
{
    LOG_INF() << "[profiling] Stop networks begin" << Log::Field("count", stopInstances.Size());

    auto errBegin = mNetworkManager->BeginBatch();
    if (!errBegin.IsNone()) {
        LOG_ERR() << "Failed to begin network batch" << Log::Field(AOS_ERROR_WRAP(errBegin));
    }

    for (const auto& instance : stopInstances) {
        auto instanceData = FindInstanceData(instance);
        if (!instanceData) {
            LOG_DBG() << "Instance already removed" << Log::Field("instance", instance);

            continue;
        }

        if (instanceData->mInfo.mType != UpdateItemTypeEnum::eService) {
            continue;
        }

        if (auto err = AddStopNetworkTask(*instanceData); !err.IsNone()) {
            LOG_ERR() << "Failed to stop network" << Log::Field("instance", instanceData->mInfo)
                      << Log::Field(AOS_ERROR_WRAP(err));

            SetInstanceState(*instanceData, InstanceStateEnum::eFailed, AOS_ERROR_WRAP(err));
        }
    }

    if (auto err = mLaunchPool.Wait(); !err.IsNone()) {
        LOG_ERR() << "Thread pool wait failed" << Log::Field(AOS_ERROR_WRAP(err));
    }

    if (errBegin.IsNone()) {
        auto failedIDs = MakeUnique<StaticArray<StaticString<cIDLen>, cMaxNumInstances>>(mAllocator);
        if (!failedIDs) {
            LOG_ERR() << "Failed to allocate failed network IDs" << Log::Field(ErrorEnum::eNoMemory);

            return;
        }

        if (auto err = mNetworkManager->FlushBatch(*failedIDs); !err.IsNone()) {
            LOG_ERR() << "Can't flush network batch" << Log::Field(AOS_ERROR_WRAP(err));
        }

        if (!failedIDs->IsEmpty()) {
            LOG_WRN() << "Network stop batch partially failed" << Log::Field("count", failedIDs->Size());
        }
    }

    LOG_INF() << "[profiling] Stop networks end";
}

void Launcher::StartInstances(const Array<InstanceInfo>& startInstances, Array<InstanceIdent>& startedInstances)
{
    LOG_INF() << "[profiling] Start instances begin" << Log::Field("count", startInstances.Size());

    for (const auto& instance : startInstances) {
        auto instanceData = FindInstanceData(instance);
        if (!instanceData) {
            LOG_ERR() << "Failed to start instance" << Log::Field("instance", instance)
                      << Log::Field(AOS_ERROR_WRAP(Error(ErrorEnum::eNotFound, "instance data not found")));

            continue;
        }

        if (instanceData->mStatus.mState != InstanceStateEnum::eInactive
            && instanceData->mStatus.mState != InstanceStateEnum::eDependency) {
            LOG_ERR() << "Failed to start instance" << Log::Field("instance", instance)
                      << Log::Field(AOS_ERROR_WRAP(Error(ErrorEnum::eWrongState, "instance not inactive")));

            continue;
        }

        if (auto err = AddStartInstanceTask(*instanceData); !err.IsNone()) {
            LOG_ERR() << "Failed to start instance" << Log::Field("instance", instance)
                      << Log::Field(AOS_ERROR_WRAP(err));

            SetInstanceState(*instanceData, InstanceStateEnum::eFailed, AOS_ERROR_WRAP(err));

            continue;
        }

        if (auto err = startedInstances.PushBack(static_cast<const InstanceIdent&>(instance)); !err.IsNone()) {
            LOG_ERR() << "Failed to add started instance" << Log::Field("instance", instance)
                      << Log::Field(AOS_ERROR_WRAP(err));
        }
    }

    if (auto err = mLaunchPool.Wait(); !err.IsNone()) {
        LOG_ERR() << "Thread pool wait failed" << Log::Field(AOS_ERROR_WRAP(err));
    }

    LOG_INF() << "[profiling] Start instances end";
}

void Launcher::RecoverItems(
    const Array<InstanceIdent>& instances, Array<InstallItem>& recoveredItems, AddInstanceTaskFunc addRetryTask)
{
    const auto isBroken = [](const InstanceData& instanceData) { return instanceData.mBrokenItem; };

    // The instance which can't be recovered fails: the instance of an item which can't be installed fails with the
    // install error, the instance of an item which was recovered by the previous stage of the request and the instance
    // which fails again after the recovery fail with the integrity error.
    auto failBroken
        = DeferRelease([this, &instances, &recoveredItems]() { FailBrokenInstances(instances, recoveredItems); });

    // The items recovered by the previous stage of the request are not recovered again.
    const auto firstNewItem = recoveredItems.Size();

    {
        LockGuard lock {mMutex};

        for (const auto& instance : instances) {
            auto instanceData = FindInstanceData(instance);
            if (!instanceData || !isBroken(*instanceData)
                || FindInstallItem(recoveredItems, instanceData->mInfo) != nullptr) {
                continue;
            }

            const auto& info = instanceData->mInfo;

            if (auto err = recoveredItems.EmplaceBack(
                    InstallItem {{info.mItemID, info.mType, info.mVersion, info.mManifestDigest}, {}});
                !err.IsNone()) {
                LOG_ERR() << "Failed to add recovery item" << Log::Field("itemID", info.mItemID)
                          << Log::Field("version", info.mVersion) << Log::Field(AOS_ERROR_WRAP(err));
            }
        }
    }

    if (recoveredItems.Size() == firstNewItem) {
        return;
    }

    LOG_INF() << "[profiling] Recover items begin" << Log::Field("itemCount", recoveredItems.Size() - firstNewItem);

    RecoverUpdateItems(recoveredItems, firstNewItem);

    for (const auto& instance : instances) {
        InstanceData* instanceData = nullptr;

        {
            LockGuard lock {mMutex};

            instanceData = FindInstanceData(instance);
            if (!instanceData || !isBroken(*instanceData)) {
                continue;
            }

            auto item = FindInstallItem(recoveredItems, instanceData->mInfo);
            if (item == nullptr || item < recoveredItems.begin() + firstNewItem) {
                continue;
            }

            if (!item->mError.IsNone()) {
                continue;
            }

            instanceData->mBrokenItem = false;
        }

        RetryRecoveredInstance(instance, *instanceData, addRetryTask);
    }

    if (auto err = mLaunchPool.Wait(); !err.IsNone()) {
        LOG_ERR() << "Thread pool wait failed" << Log::Field(AOS_ERROR_WRAP(err));
    }

    LOG_INF() << "[profiling] Recover items end";
}

const Launcher::InstallItem* Launcher::FindInstallItem(const Array<InstallItem>& items, const InstanceInfo& instance)
{
    auto item = items.FindIf([&instance](const InstallItem& item) {
        return item.mID == instance.mItemID && item.mVersion == instance.mVersion;
    });

    return item != items.end() ? item : nullptr;
}

void Launcher::FailBrokenInstances(const Array<InstanceIdent>& instances, const Array<InstallItem>& recoveredItems)
{
    LockGuard lock {mMutex};

    for (const auto& instance : instances) {
        auto instanceData = FindInstanceData(instance);
        if (!instanceData || !instanceData->mBrokenItem) {
            continue;
        }

        auto item = FindInstallItem(recoveredItems, instanceData->mInfo);

        instanceData->mStatus.mState = InstanceStateEnum::eFailed;
        instanceData->mStatus.mError = item != nullptr && !item->mError.IsNone() ? item->mError : ErrorEnum::eIntegrity;
        instanceData->mBrokenItem    = false;
    }
}

void Launcher::RecoverUpdateItems(Array<InstallItem>& recoveredItems, size_t firstNewItem)
{
    // Each item is recovered once per request.
    for (auto item = recoveredItems.begin() + firstNewItem; item != recoveredItems.end(); ++item) {
        if (auto err = mLaunchPool.AddTask([this, item](void*) {
                LOG_WRN() << "Recover update item" << Log::Field("itemID", item->mID)
                          << Log::Field("version", item->mVersion);

                item->mError = InstallUpdateItem(*item);
                if (!item->mError.IsNone()) {
                    LOG_ERR() << "Recover update item failed" << Log::Field("itemID", item->mID)
                              << Log::Field("version", item->mVersion) << Log::Field(AOS_ERROR_WRAP(item->mError));
                }
            });
            !err.IsNone()) {
            item->mError = AOS_ERROR_WRAP(err);
        }
    }

    if (auto err = mLaunchPool.Wait(); !err.IsNone()) {
        LOG_ERR() << "Thread pool wait failed" << Log::Field(AOS_ERROR_WRAP(err));
    }
}

void Launcher::RetryRecoveredInstance(
    const InstanceIdent& instance, InstanceData& instanceData, AddInstanceTaskFunc addRetryTask)
{
    if (auto err = (this->*addRetryTask)(instanceData); !err.IsNone()) {
        LOG_ERR() << "Failed to retry instance" << Log::Field("instance", instance) << Log::Field(AOS_ERROR_WRAP(err));

        SetInstanceState(instanceData, InstanceStateEnum::eFailed, AOS_ERROR_WRAP(err));
    }
}

Error Launcher::AddStartInstanceTask(InstanceData& instanceData)
{
    auto runtime = FindInstanceRuntime(instanceData.mInfo.mRuntimeID);
    if (runtime == nullptr) {
        return AOS_ERROR_WRAP(Error(ErrorEnum::eNotFound, "runtime not found"));
    }

    if (auto err = mLaunchPool.AddTask([this, runtime, &instanceData](void*) {
            // The broken content is recovered and the instance is started again.
            if (auto err = LaunchInstance(runtime, instanceData); !err.IsNone()) {
                ScheduleRecoveryOrFail(instanceData, err);
            }
        });
        !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error Launcher::LaunchInstance(RuntimeItf* runtime, InstanceData& instanceData)
{
    SetInstanceState(instanceData, InstanceStateEnum::eActivating);

    // The configs of the instance restored on module start are loaded by its start.
    if (instanceData.mInfo.mType == UpdateItemTypeEnum::eService && !instanceData.mConfigsLoaded) {
        if (auto err = LoadInstanceData(instanceData); !err.IsNone()) {
            LOG_ERR() << "Failed to start instance" << Log::Field("instance", instanceData.mInfo)
                      << Log::Field(AOS_ERROR_WRAP(err));

            return AOS_ERROR_WRAP(err);
        }
    }

    // The instance waiting for a dependency is started by the dependency thread when the dependency status changes. The
    // instance which was running before the request keeps running whatever the state of its dependencies is.
    if (instanceData.mHasDependencies && !instanceData.mWasActive) {
        auto [satisfied, err] = CheckDependencies(instanceData.mInfo);
        if (!err.IsNone()) {
            LOG_ERR() << "Failed to start instance" << Log::Field("instance", instanceData.mInfo)
                      << Log::Field(AOS_ERROR_WRAP(err));

            return AOS_ERROR_WRAP(err);
        }

        if (!satisfied) {
            LOG_INF() << "Instance waits for dependencies" << Log::Field("instance", instanceData.mInfo);

            SetInstanceState(instanceData, InstanceStateEnum::eDependency);

            return ErrorEnum::eNone;
        }
    }

    if (auto err = StartInstance(runtime, instanceData); !err.IsNone()) {
        LOG_ERR() << "Failed to start instance" << Log::Field("instance", instanceData.mInfo)
                  << Log::Field(AOS_ERROR_WRAP(err));

        return AOS_ERROR_WRAP(err);
    }

    SetInstanceState(instanceData, InstanceStateEnum::eActive);

    return ErrorEnum::eNone;
}

Error Launcher::StartInstance(aos::sm::launcher::RuntimeItf* runtime, InstanceData& instanceData) const
{
    LOG_INF() << "Start instance" << Log::Field("instance", instanceData.mInfo)
              << Log::Field("runtimeID", instanceData.mInfo.mRuntimeID)
              << Log::Field("manifestDigest", instanceData.mInfo.mManifestDigest);

    if (auto err = runtime->StartInstance(instanceData.mInfo, instanceData.mStatus);
        !err.IsNone() && !err.Is(ErrorEnum::eAlreadyExist)) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error Launcher::AppendInstancesWithModifiedParams(
    const Array<InstanceInfo>& startInstances, Array<InstanceIdent>& stopInstances)
{
    for (const auto& startInstance : startInstances) {
        const auto* const instanceData = FindInstanceData(startInstance);
        if (!instanceData) {
            continue;
        }

        if (!IsRestartRequired(instanceData->mInfo, startInstance)) {
            continue;
        }

        if (stopInstances.Contains(startInstance)) {
            continue;
        }

        LOG_DBG() << "Instance parameters modified, adding to stop list" << Log::Field("instance", startInstance);

        if (auto err = stopInstances.EmplaceBack(startInstance);
            !err.IsNone()) { // NOSONAR cpp:S5912 - intentional InstanceIdent from InstanceInfo
            return AOS_ERROR_WRAP(err);
        }
    }

    return ErrorEnum::eNone;
}

Error Launcher::InstallUpdateItem(const imagemanager::UpdateItemInfo& item)
{
    {
        LockGuard lock {mMutex};

        if (mInstallsCanceled) {
            return AOS_ERROR_WRAP(Error(ErrorEnum::eCanceled, "launcher is stopping"));
        }

        mNumInstalls++;
    }

    auto err = mImageManager->InstallItem(item);

    LockGuard lock {mMutex};

    mNumInstalls--;

    if (auto notifyErr = mCondVar.NotifyAll(); !notifyErr.IsNone()) {
        LOG_ERR() << "Can't notify installs" << Log::Field(AOS_ERROR_WRAP(notifyErr));
    }

    return err;
}

void Launcher::CancelInstalls()
{
    {
        LockGuard lock {mMutex};

        mInstallsCanceled = true;
    }

    // An install which passed the check above may reach the image manager after Cancel resets its context, so cancel
    // again until all of them return.
    while (true) {
        if (auto err = mImageManager->Cancel(); !err.IsNone()) {
            LOG_ERR() << "Can't cancel installs" << Log::Field(AOS_ERROR_WRAP(err));
        }

        UniqueLock lock {mMutex};

        if (auto err = mCondVar.Wait(lock, cCancelInstallsPeriod, [this]() { return mNumInstalls == 0; });
            err.IsNone() || !err.Is(ErrorEnum::eTimeout)) {
            return;
        }
    }
}

void Launcher::WaitDependencyStart()
{
    UniqueLock lock {mMutex};

    // The dependent instances being started use the launch thread pool and the instances data.
    if (auto err = mCondVar.Wait(lock, [this]() { return !mDependencyStartInProgress; }); !err.IsNone()) {
        LOG_ERR() << "Can't wait for dependent instances start" << Log::Field(AOS_ERROR_WRAP(err));
    }
}

Error Launcher::StartLaunch()
{
    UniqueLock lock {mMutex};

    // The request received while the module start recovery waits for the CM is processed after the recovery. The
    // request received while dependent instances are started is answered at once and launched after they are started.
    if (auto err = mCondVar.Wait(lock, [this]() { return !mModuleStartRecovery; }); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (mLaunchInProgress) {
        return AOS_ERROR_WRAP(ErrorEnum::eWrongState);
    }

    mLaunchInProgress = true;

    return ErrorEnum::eNone;
}

void Launcher::FinishLaunch()
{
    LockGuard lock {mMutex};

    mLaunchInProgress    = false;
    mModuleStartRecovery = false;

    StartTTLTimer();

    if (auto err = mCondVar.NotifyAll(); !err.IsNone()) {
        LOG_ERR() << "Can't notify launcher" << Log::Field(AOS_ERROR_WRAP(err));
    }
}

Launcher::InstanceData* Launcher::FindInstanceData(const InstanceIdent& instanceIdent)
{
    if (auto it = mInstances.FindIf([&instanceIdent](const auto& instance) {
            return static_cast<const InstanceIdent&>(instance.mInfo) == instanceIdent;
        });
        it != mInstances.end()) {
        return it;
    }

    return nullptr;
}

const Launcher::InstanceData* Launcher::FindInstanceData(const InstanceIdent& instanceIdent) const
{
    if (auto it = mInstances.FindIf([&instanceIdent](const auto& instance) {
            return static_cast<const InstanceIdent&>(instance.mInfo) == instanceIdent;
        });
        it != mInstances.end()) {
        return it;
    }

    return nullptr;
}

Launcher::InstanceData* Launcher::FindInstanceDataByID(const String& instanceID)
{
    if (auto it = mInstances.FindIf([&instanceID](const auto& instance) { return instance.mInstanceID == instanceID; });
        it != mInstances.end()) {
        return it;
    }

    return nullptr;
}

RuntimeItf* Launcher::FindInstanceRuntime(const String& runtimeID)
{
    if (auto it = mRuntimes.FindIf([&runtimeID](const auto& it) { return it.mSecond == runtimeID; });
        it != mRuntimes.end()) {
        return it->mFirst;
    }

    return nullptr;
}

const RuntimeItf* Launcher::FindInstanceRuntime(const String& runtimeID) const
{
    if (auto it = mRuntimes.FindIf([&runtimeID](const auto& it) { return it.mSecond == runtimeID; });
        it != mRuntimes.end()) {
        return it->mFirst;
    }

    return nullptr;
}

RuntimeItf* Launcher::FindInstanceRuntime(const InstanceIdent& instanceIdent)
{
    const auto* const instanceData = FindInstanceData(instanceIdent);
    if (!instanceData) {
        return nullptr;
    }

    return FindInstanceRuntime(instanceData->mInfo.mRuntimeID);
}

const RuntimeItf* Launcher::FindInstanceRuntime(const InstanceIdent& instanceIdent) const
{
    const auto* const instanceData = FindInstanceData(instanceIdent);
    if (!instanceData) {
        return nullptr;
    }

    return FindInstanceRuntime(instanceData->mInfo.mRuntimeID);
}

void Launcher::GetRemoveUpdateItems(const Array<InstanceIdent>& stopInstances,
    const Array<InstanceInfo>& startInstances, Array<UpdateItemInfo>& removeItems)
{
    for (const auto& instanceIdent : stopInstances) {
        const auto* const instanceData = FindInstanceData(instanceIdent);
        if (!instanceData) {
            LOG_ERR() << "Instance not found, skip removing update item" << Log::Field("instance", instanceIdent);

            continue;
        }

        if (auto it = startInstances.FindIf([&instanceData](const auto& item) {
                return item.mItemID == instanceData->mInfo.mItemID && item.mVersion == instanceData->mInfo.mVersion;
            });
            it != startInstances.end()) {
            continue;
        }

        if (auto it = removeItems.FindIf([&instanceData](const auto& item) {
                return item.mItemID == instanceData->mInfo.mItemID && item.mVersion == instanceData->mInfo.mVersion;
            });
            it == removeItems.end()) {
            (void)removeItems.EmplaceBack(UpdateItemInfo {instanceData->mInfo.mItemID, instanceData->mInfo.mVersion});
        }
    }
}

void Launcher::RemoveUpdateItems(const Array<UpdateItemInfo>& removeItems)
{
    for (const auto& updateItem : removeItems) {
        if (auto err = mLaunchPool.AddTask([this, &updateItem](void*) {
                if (auto err = mImageManager->RemoveItem(updateItem.mItemID, updateItem.mVersion);
                    !err.IsNone() && !err.Is(ErrorEnum::eNotFound)) {
                    LOG_ERR() << "Remove update item failed" << Log::Field("itemID", updateItem.mItemID)
                              << Log::Field("version", updateItem.mVersion) << Log::Field(AOS_ERROR_WRAP(err));
                }
            });
            !err.IsNone()) {
            LOG_ERR() << "Remove update item failed" << Log::Field("itemID", updateItem.mItemID)
                      << Log::Field("version", updateItem.mVersion) << Log::Field(AOS_ERROR_WRAP(err));

            continue;
        }
    }

    if (auto err = mLaunchPool.Wait(); !err.IsNone()) {
        LOG_ERR() << "Thread pool wait failed" << Log::Field(AOS_ERROR_WRAP(err));
    }
}

void Launcher::InstallUpdateItems(const Array<InstanceInfo>& startInstances, Array<InstallItem>& installItems)
{
    // The image manager reports all stored item versions, including the ones kept in the cache.
    auto currentItems = MakeUnique<StaticArray<UpdateItemStatus, cMaxNumUpdateItems * 2>>(mAllocator);
    if (!currentItems) {
        LOG_ERR() << "Failed to allocate current items" << Log::Field(ErrorEnum::eNoMemory);

        return;
    }

    if (auto err = mItemStatusProvider->GetItemsStatuses(*currentItems); !err.IsNone()) {
        LOG_ERR() << "Get update items statuses failed" << Log::Field(AOS_ERROR_WRAP(err));

        currentItems->Clear();
    }

    for (const auto& startInstance : startInstances) {
        if (auto it = currentItems->FindIf([&startInstance](const auto& item) {
                return item.mItemID == startInstance.mItemID && item.mVersion == startInstance.mVersion;
            });
            it != currentItems->end() && it->mState == ItemStateEnum::eInstalled) {
            continue;
        }

        if (auto it = installItems.FindIf([&startInstance](const auto& item) {
                return item.mID == startInstance.mItemID && item.mVersion == startInstance.mVersion;
            });
            it == installItems.end()) {
            if (auto err = installItems.EmplaceBack(InstallItem {
                    {startInstance.mItemID, startInstance.mType, startInstance.mVersion, startInstance.mManifestDigest},
                    {}});
                !err.IsNone()) {
                LOG_ERR() << "Failed to add install item" << Log::Field("itemID", startInstance.mItemID)
                          << Log::Field("version", startInstance.mVersion) << Log::Field(AOS_ERROR_WRAP(err));
            }
        }
    }

    for (auto& installItem : installItems) {
        if (auto err = mLaunchPool.AddTask([this, &installItem](void*) {
                if (auto err = InstallUpdateItem(installItem); !err.IsNone()) {
                    installItem.mError = AOS_ERROR_WRAP(err);

                    LOG_ERR() << "Install update item failed" << Log::Field("itemID", installItem.mID)
                              << Log::Field("version", installItem.mVersion) << Log::Field(AOS_ERROR_WRAP(err));
                }
            });
            !err.IsNone()) {
            installItem.mError = AOS_ERROR_WRAP(err);

            LOG_ERR() << "Install update item failed" << Log::Field("itemID", installItem.mID)
                      << Log::Field("version", installItem.mVersion) << Log::Field(AOS_ERROR_WRAP(err));

            continue;
        }
    }

    if (auto err = mLaunchPool.Wait(); !err.IsNone()) {
        LOG_ERR() << "Thread pool wait failed" << Log::Field(AOS_ERROR_WRAP(err));
    }
}

RetWithError<Launcher::InstanceData*> Launcher::AddInstanceData(const InstanceInfo& instanceInfo)
{
    LockGuard lock {mMutex};

    LOG_DBG() << "Add instance data" << Log::Field("instance", instanceInfo);

    if (auto err = mInstances.EmplaceBack(); !err.IsNone()) {
        return {nullptr, AOS_ERROR_WRAP(err)};
    }

    auto itInstance = &mInstances.Back();

    itInstance->mInfo = instanceInfo;
    static_cast<InstanceIdent&>(itInstance->mStatus)
        = instanceInfo; // NOSONAR cpp:S5912 - intentional copy of InstanceIdent base only
    itInstance->mStatus.mRuntimeID  = instanceInfo.mRuntimeID;
    itInstance->mStatus.mState      = InstanceStateEnum::eInactive;
    itInstance->mStatus.mPersistent = instanceInfo.mPersistent;

    if (auto err = mInstanceIDProvider->GetInstanceID(instanceInfo, itInstance->mInstanceID); !err.IsNone()) {
        (void)mInstances.Erase(itInstance);

        return {nullptr, AOS_ERROR_WRAP(err)};
    }

    return itInstance;
}

Error Launcher::ReleaseInstance(const InstanceData& instanceData)
{
    LOG_DBG() << "Remove instance" << Log::Field("instance", instanceData.mInfo);

    if (auto err = mStorage->RemoveInstanceInfo(instanceData.mInfo); !err.IsNone() && !err.Is(ErrorEnum::eNotFound)) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto err = mNetworkManager->ReleaseInstanceNetwork(instanceData.mInstanceID, instanceData.mInfo.mOwnerID);
        !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

void Launcher::RemoveInstances(const Array<InstanceIdent>& instances)
{
    for (const auto& instanceIdent : instances) {
        auto instanceData = FindInstanceData(instanceIdent);
        if (!instanceData) {
            LOG_ERR() << "Instance data not found, skip removing" << Log::Field("instance", instanceIdent);

            continue;
        }

        if (auto err = mLaunchPool.AddTask([this, instanceData](void*) {
                if (auto err = ReleaseInstance(*instanceData); !err.IsNone()) {
                    LOG_ERR() << "Failed to remove instance" << Log::Field("instance", instanceData->mInfo)
                              << Log::Field(AOS_ERROR_WRAP(err));

                    SetInstanceState(*instanceData, InstanceStateEnum::eFailed, AOS_ERROR_WRAP(err));
                }
            });
            !err.IsNone()) {
            LOG_ERR() << "Failed to remove instance" << Log::Field("instance", instanceData->mInfo)
                      << Log::Field(AOS_ERROR_WRAP(err));

            SetInstanceState(*instanceData, InstanceStateEnum::eFailed, AOS_ERROR_WRAP(err));
        }
    }

    if (auto err = mLaunchPool.Wait(); !err.IsNone()) {
        LOG_ERR() << "Thread pool wait failed" << Log::Field(AOS_ERROR_WRAP(err));
    }

    LockGuard lock {mMutex};

    for (const auto& instanceIdent : instances) {
        LOG_DBG() << "Remove instance data" << Log::Field("instance", instanceIdent);

        (void)mInstances.RemoveIf([this, &instanceIdent](const auto& instance) {
            return static_cast<const InstanceIdent&>(instance.mInfo) == instanceIdent;
        });
    }
}

void Launcher::SetInstanceState(InstanceData& instance, const InstanceState& state, const Error& error)
{
    LockGuard lock {mMutex};

    if (instance.mStatus.mState == state) {
        return;
    }

    instance.mStatus.mState = state;
    instance.mStatus.mError = error;
}

void Launcher::ScheduleRecoveryOrFail(InstanceData& instance, const Error& error)
{
    // The instance with broken content keeps its state until its item is recovered: RecoverItems fails it only if the
    // recovery doesn't help, so the integrity error isn't reported while the instance is being recovered.
    if (error.Is(ErrorEnum::eIntegrity)) {
        LockGuard lock {mMutex};

        instance.mBrokenItem = true;

        return;
    }

    SetInstanceState(instance, InstanceStateEnum::eFailed, error);
}

Error Launcher::LoadInstanceConfigs(
    const InstanceInfo& instance, oci::ItemConfig& itemConfig, oci::ImageConfig& imageConfig)
{

    auto path = MakeUnique<StaticString<cFilePathLen>>(mAllocator);
    if (!path) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    if (auto err = mItemInfoProvider->GetBlobPath(instance.mManifestDigest, *path); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    auto manifest = MakeUnique<oci::ImageManifest>(mAllocator);
    if (!manifest) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    if (auto err = mOCISpec->LoadImageManifest(*path, *manifest); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (!manifest->mItemConfig.HasValue()) {
        return AOS_ERROR_WRAP(Error(ErrorEnum::eNotFound, "item config not found in manifest"));
    }

    if (auto err = mItemInfoProvider->GetBlobPath(manifest->mItemConfig->mDigest, *path); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto err = mOCISpec->LoadItemConfig(*path, itemConfig); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto err = mItemInfoProvider->GetBlobPath(manifest->mConfig.mDigest, *path); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto err = mOCISpec->LoadImageConfig(*path, imageConfig); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error Launcher::GetInstanceNetworkConfig(const InstanceInfo& instance, const oci::ItemConfig& itemConfig,
    const oci::ImageConfig& imageConfig, networkmanager::InstanceNetworkConfig& networkConfig)
{
    networkConfig.mInstanceIdent = static_cast<const InstanceIdent&>(instance);

    auto resourceInfo = MakeUnique<resourcemanager::ResourceInfo>(mAllocator);
    if (!resourceInfo) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    for (const auto& resource : itemConfig.mResources) {

        if (auto err = mResourceInfoProvider->GetResourceInfo(resource.mName, *resourceInfo); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }

        if (auto err = networkConfig.mHosts.Insert(
                networkConfig.mHosts.end(), resourceInfo->mHosts.begin(), resourceInfo->mHosts.end());
            !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    }

    if (itemConfig.mHostname.HasValue()) {
        networkConfig.mHostname = *itemConfig.mHostname;
    }

    if (itemConfig.mQuotas.mDownloadSpeed.HasValue()) {
        networkConfig.mIngressKbit = *itemConfig.mQuotas.mDownloadSpeed;
    }

    if (itemConfig.mQuotas.mUploadSpeed.HasValue()) {
        networkConfig.mEgressKbit = *itemConfig.mQuotas.mUploadSpeed;
    }

    if (itemConfig.mQuotas.mDownloadLimit.HasValue()) {
        networkConfig.mDownloadLimit = *itemConfig.mQuotas.mDownloadLimit;
    }

    if (itemConfig.mQuotas.mUploadLimit.HasValue()) {
        networkConfig.mUploadLimit = *itemConfig.mQuotas.mUploadLimit;
    }

    if (auto err = networkConfig.mExposedPorts.Assign(imageConfig.mConfig.mExposedPorts); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto err = networkConfig.mAllowedConnections.Assign(itemConfig.mAllowedConnections); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error Launcher::CreateNetwork(
    const InstanceData& instanceData, const oci::ItemConfig& itemConfig, const oci::ImageConfig& imageConfig)
{
    auto networkConfig = MakeUnique<networkmanager::InstanceNetworkConfig>(mAllocator);
    if (!networkConfig) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    if (auto err = GetInstanceNetworkConfig(instanceData.mInfo, itemConfig, imageConfig, *networkConfig);
        !err.IsNone()) {
        return err;
    }

    if (auto err
        = mNetworkManager->CreateInstanceNetwork(instanceData.mInstanceID, instanceData.mInfo.mOwnerID, *networkConfig);
        !err.IsNone() && !err.Is(ErrorEnum::eAlreadyExist)) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

} // namespace aos::sm::launcher
