/*
 * Copyright (C) 2025 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef AOS_CORE_SM_LAUNCHER_LAUNCHER_HPP_
#define AOS_CORE_SM_LAUNCHER_LAUNCHER_HPP_

#include <core/common/cloudconnection/itf/cloudconnection.hpp>
#include <core/common/crypto/itf/uuid.hpp>
#include <core/common/imagemanager/itf/iteminfoprovider.hpp>
#include <core/common/imagemanager/itf/itemstatusprovider.hpp>
#include <core/common/instancestatusprovider/itf/instancestatusprovider.hpp>
#include <core/common/monitoring/itf/instanceinfoprovider.hpp>
#include <core/common/ocispec/itf/ocispec.hpp>
#include <core/common/statushandler/itf/handler.hpp>
#include <core/common/statushandler/itf/provider.hpp>
#include <core/common/tools/map.hpp>
#include <core/common/tools/memory.hpp>
#include <core/common/tools/thread.hpp>
#include <core/common/tools/timer.hpp>
#include <core/common/types/instance.hpp>
#include <core/sm/imagemanager/itf/imagemanager.hpp>
#include <core/sm/networkmanager/itf/networkmanager.hpp>
#include <core/sm/resourcemanager/itf/resourceinfoprovider.hpp>

#include "itf/instanceidprovider.hpp"
#include "itf/instancestatusreceiver.hpp"
#include "itf/launcher.hpp"
#include "itf/runtime.hpp"
#include "itf/runtimeinfoprovider.hpp"
#include "itf/storage.hpp"

namespace aos::sm::launcher {

/** @addtogroup sm Service Manager
 *  @{
 */

/**
 * Launcher implementation.
 */
class Launcher : public LauncherItf,
                 public InstanceStatusReceiverItf,
                 public RuntimeInfoProviderItf,
                 public monitoring::InstanceInfoProviderItf,
                 private cloudconnection::ConnectionListenerItf,
                 private aos::statushandler::ListenerItf {
public:
    /**
     * Initializes launcher.
     *
     * @param allocator allocator to use for temporary objects.
     * @param runtimes available runtimes.
     * @param imageManager image manager.
     * @param itemStatusProvider item status provider.
     * @param statusHandler instance status handler.
     * @param statusProvider instance status provider.
     * @param storage storage.
     * @param ociSpec OCI spec.
     * @param itemInfoProvider item info provider.
     * @param cloudConnection cloud connection.
     * @param networkManager network manager.
     * @param instanceIDProvider instance ID provider.
     * @param resourceInfoProvider resource info provider.
     *
     * @return Error.
     */
    Error Init(AllocatorItf& allocator, const Array<RuntimeItf*>& runtimes, imagemanager::ImageManagerItf& imageManager,
        common::imagemanager::ItemStatusProviderItf& itemStatusProvider, aos::statushandler::HandlerItf& statusHandler,
        aos::statushandler::ProviderItf& statusProvider, StorageItf& storage, oci::OCISpecItf& ociSpec,
        common::imagemanager::ItemInfoProviderItf& itemInfoProvider,
        cloudconnection::CloudConnectionItf& cloudConnection, networkmanager::NetworkManagerItf& networkManager,
        InstanceIDProviderItf& instanceIDProvider, resourcemanager::ResourceInfoProviderItf& resourceInfoProvider);

    /**
     * Starts launcher.
     *
     * @return Error.
     */
    Error Start();

    /**
     * Stops launcher.
     *
     * @return Error.
     */
    Error Stop();

    /**
     * Runs the desired set of node instances.
     *
     * @param instances desired set of node instances.
     * @param[out] statuses initial node instances statuses.
     * @return Error.
     */
    Error RunInstances(const Array<InstanceInfo>& instances, Array<InstanceStatus>& statuses) override;

    /**
     * Receives instances statuses.
     *
     * @param statuses instances statuses.
     * @return Error.
     */
    Error OnInstancesStatusesReceived(const Array<InstanceStatus>& statuses) override;

    /**
     * Notifies that runtime requires reboot.
     *
     * @param runtimeID runtime identifier.
     * @return Error.
     */
    Error RebootRequired(const String& runtimeID) override;

    /**
     * Returns current statuses of running instances.
     *
     * @param[out] statuses instances statuses.
     * @return Error.
     */
    Error GetInstancesStatuses(Array<InstanceStatus>& statuses) override;

    /**
     * Subscribes status notifications.
     *
     * @param listener status listener.
     * @return Error.
     */
    Error SubscribeListener(instancestatusprovider::ListenerItf& listener) override;

    /**
     * Unsubscribes from status notifications.
     *
     * @param listener status listener.
     * @return Error.
     */
    Error UnsubscribeListener(instancestatusprovider::ListenerItf& listener) override;

    /**
     * Gets instance monitoring parameters.
     *
     * @param instanceIdent instance ident.
     * @param[out] params instance monitoring parameters.
     * @return Error eNotSupported if instance monitoring is not supported.
     */
    Error GetInstanceMonitoringParams(
        const InstanceIdent& instanceIdent, InstanceMonitoringParams& params) const override;

    /**
     * Returns instance monitoring data.
     *
     * @param instanceIdent instance ident.
     * @param[out] monitoringData instance monitoring data.
     * @return Error.
     */
    Error GetInstanceMonitoringData(
        const InstanceIdent& instanceIdent, monitoring::InstanceMonitoringData& monitoringData) override;

    /**
     * Returns runtimes infos.
     *
     * @param[out] runtimes runtime infos.
     * @return Error.
     */
    Error GetRuntimesInfos(Array<RuntimeInfo>& runtimes) const override;

private:
    struct InstanceData {
        InstanceInfo         mInfo;
        InstanceStatus       mStatus;
        StaticString<cIDLen> mInstanceID;
        Duration             mOfflineTTL;
        bool                 mConfigsLoaded {};
        bool                 mHasDependencies {};
        bool                 mWasActive {};
        bool                 mBrokenItem {};
    };

    struct UpdateItemInfo {
        StaticString<cIDLen>      mItemID;
        StaticString<cVersionLen> mVersion;
    };

    struct InstallItem : imagemanager::UpdateItemInfo {
        Error mError;
    };

    using AddInstanceTaskFunc = Error (Launcher::*)(InstanceData& instanceData);

    static constexpr auto cOIDNamespace         = "6ba7b812-9dad-11d1-80b4-00c04fd430c8";
    static constexpr auto cThreadTaskSize       = 512;
    static constexpr auto cMaxNumSubscribers    = 4;
    static constexpr auto cCancelInstallsPeriod = Time::cMilliseconds * 100;

    void               OnConnect() override;
    void               OnDisconnect() override;
    void               OnInstanceStatusChanged(const InstanceStatus& status) override;
    void               RunRebootThread();
    void               RunDependencyThread();
    void               StartDependentInstances();
    Error              LaunchInstance(RuntimeItf* runtime, InstanceData& instanceData);
    RetWithError<bool> CheckDependencies(const InstanceInfo& instance);
    void               HandleOfflineTTLs();
    Error              LoadInstanceData(InstanceData& instanceData);
    Error              HandleComponentStatus(const aos::InstanceStatus& status);
    Error GetStopInstances(const Array<InstanceInfo>& instances, Array<InstanceIdent>& stopInstances) const;
    Error GetRunInstancesStatuses(const Array<InstanceInfo>& instances, const Array<InstanceIdent>& stopInstances,
        Array<InstanceStatus>& statuses) const;
    void  RunInstancesImpl(Array<InstanceIdent>& stopInstances, const Array<InstanceInfo>& startInstances);
    void  StopInstances(const Array<InstanceIdent>& stopInstances);
    Error AddStopInstanceTask(InstanceData& instanceData);
    void  StopNetworks(const Array<InstanceIdent>& stopInstances);
    Error AddStopNetworkTask(InstanceData& instanceData);
    Error StopInstance(aos::sm::launcher::RuntimeItf* runtime, InstanceData& instanceData) const;
    void  StopAllInstances();
    void  StopAllNetworks();
    Error PrepareInstance(InstanceData& instanceData);
    void  PrepareInstances(const Array<InstanceInfo>& startInstances, const Array<InstallItem>& installItems,
         Array<InstanceIdent>& preparedInstances);
    Error AddPrepareInstanceTask(InstanceData& instanceData);
    void  StartNetworks(const Array<InstanceInfo>& startInstances);
    Error AddStartNetworkTask(InstanceData& instanceData);
    void  StartInstances(const Array<InstanceInfo>& startInstances, Array<InstanceIdent>& startedInstances);
    void  RecoverItems(
         const Array<InstanceIdent>& instances, Array<InstallItem>& recoveredItems, AddInstanceTaskFunc addRetryTask);
    void FailBrokenInstances(const Array<InstanceIdent>& instances, const Array<InstallItem>& recoveredItems);
    void RecoverUpdateItems(Array<InstallItem>& recoveredItems, size_t firstNewItem);
    void RetryRecoveredInstance(
        const InstanceIdent& instance, InstanceData& instanceData, AddInstanceTaskFunc addRetryTask);
    Error AddStartInstanceTask(InstanceData& instanceData);
    Error StartInstance(aos::sm::launcher::RuntimeItf* runtime, InstanceData& instanceData) const;
    Error AppendInstancesWithModifiedParams(
        const Array<InstanceInfo>& startInstances, Array<InstanceIdent>& stopInstances);
    Error StartLaunch();
    void  WaitDependencyStart();
    void  FinishLaunch();
    void  GetRemoveUpdateItems(const Array<InstanceIdent>& stopInstances, const Array<InstanceInfo>& startInstances,
         Array<UpdateItemInfo>& removeItems);
    void  RemoveUpdateItems(const Array<UpdateItemInfo>& removeItems);
    void  InstallUpdateItems(const Array<InstanceInfo>& startInstances, Array<InstallItem>& installItems);
    Error InstallUpdateItem(const imagemanager::UpdateItemInfo& item);
    void  CancelInstalls();
    RetWithError<InstanceData*> AddInstanceData(const InstanceInfo& instanceInfo);
    Error                       ReleaseInstance(const InstanceData& instanceData);
    void                        RemoveInstances(const Array<InstanceIdent>& instances);
    void  SetInstanceState(InstanceData& instance, const InstanceState& state, const Error& error = ErrorEnum::eNone);
    void  ScheduleRecoveryOrFail(InstanceData& instance, const Error& error);
    Error LoadInstanceConfigs(const InstanceInfo& instance, oci::ItemConfig& itemConfig, oci::ImageConfig& imageConfig);
    Error GetInstanceNetworkConfig(const InstanceInfo& instance, const oci::ItemConfig& itemConfig,
        const oci::ImageConfig& imageConfig, networkmanager::InstanceNetworkConfig& networkConfig);
    Error CreateNetwork(
        const InstanceData& instanceData, const oci::ItemConfig& itemConfig, const oci::ImageConfig& imageConfig);

    InstanceData*       FindInstanceData(const InstanceIdent& instanceIdent);
    const InstanceData* FindInstanceData(const InstanceIdent& instanceIdent) const;
    InstanceData*       FindInstanceDataByID(const String& instanceID);
    RuntimeItf*         FindInstanceRuntime(const String& runtimeID);
    const RuntimeItf*   FindInstanceRuntime(const String& runtimeID) const;
    RuntimeItf*         FindInstanceRuntime(const InstanceIdent& instanceIdent);
    const RuntimeItf*   FindInstanceRuntime(const InstanceIdent& instanceIdent) const;
    Optional<Duration>  GetMinOfflineTTL() const;
    void                StartTTLTimer();
    void                StopExpiredInstances(UniqueLock<Mutex>& lock);
    void                SetNodeInstancesStatuses();
    void                UpdateRuntimeStatus(const InstanceStatus& status);
    Error               InitInstances(const Array<InstanceInfo>& instancesInfo);

    static const InstallItem* FindInstallItem(const Array<InstallItem>& items, const InstanceInfo& instance);

    AllocatorItf*                                                         mAllocator {};
    StaticArray<instancestatusprovider::ListenerItf*, cMaxNumSubscribers> mSubscribers;
    Thread<cThreadTaskSize>                                               mThread;
    Thread<cThreadTaskSize>                                               mRebootThread;
    Thread<cThreadTaskSize>                                               mDependencyThread;
    Mutex                                                                 mDependencyMutex;
    Mutex                                                                 mDependencyCheckMutex;
    ConditionalVariable                                                   mDependencyCondVar;
    bool                                                                  mDependencyThreadRunning {};
    bool                                                                  mDependenciesChanged {};
    bool                                                                  mDependencyStartInProgress {};
    bool                                                                  mStopDependencyStart {};
    Timer                                                                 mOfflineTTLHandler;
    ThreadPool<cMaxNumConcurrentItems, cMaxNumInstances, cThreadTaskSize> mLaunchPool;
    ThreadPool<cMaxNumConcurrentItems, cMaxNumInstances, cThreadTaskSize> mOfflineTTLPool;
    mutable Mutex                                                         mMutex;
    Mutex                                                                 mSubscribersMutex;
    mutable ConditionalVariable                                           mCondVar;
    size_t                                                                mNumInstalls {};
    bool                                                                  mInstallsCanceled {};
    StaticArray<InstanceData, cMaxNumInstances>                           mInstances;
    StaticMap<RuntimeItf*, StaticString<cIDLen>, cMaxNumNodeRuntimes>     mRuntimes;
    StaticArray<StaticString<cIDLen>, cMaxNumNodeRuntimes>                mRebootQueue;
    imagemanager::ImageManagerItf*                                        mImageManager {};
    common::imagemanager::ItemStatusProviderItf*                          mItemStatusProvider {};
    StorageItf*                                                           mStorage {};
    aos::statushandler::HandlerItf*                                       mStatusHandler {};
    aos::statushandler::ProviderItf*                                      mStatusProvider {};
    oci::OCISpecItf*                                                      mOCISpec {};
    common::imagemanager::ItemInfoProviderItf*                            mItemInfoProvider {};
    cloudconnection::CloudConnectionItf*                                  mCloudConnection {};
    networkmanager::NetworkManagerItf*                                    mNetworkManager {};
    InstanceIDProviderItf*                                                mInstanceIDProvider {};
    resourcemanager::ResourceInfoProviderItf*                             mResourceInfoProvider {};
    bool                                                                  mLaunchInProgress {};
    bool                                                                  mIsRunning {};
    bool                                                                  mFirstStart {true};
    bool                                                                  mModuleStartRecovery {};
    Optional<Time>                                                        mOfflineTime {};
};

} // namespace aos::sm::launcher

#endif
