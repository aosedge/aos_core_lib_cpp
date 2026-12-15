/*
 * Copyright (C) 2025 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef AOS_CORE_CM_LAUNCHER_LAUNCHER_HPP_
#define AOS_CORE_CM_LAUNCHER_LAUNCHER_HPP_

#include <core/cm/alerts/itf/provider.hpp>
#include <core/cm/storagestate/itf/storagestate.hpp>
#include <core/cm/unitconfig/itf/nodeconfigprovider.hpp>
#include <core/common/iamclient/itf/identprovider.hpp>
#include <core/common/imagemanager/itf/iteminfoprovider.hpp>
#include <core/common/ocispec/itf/ocispec.hpp>
#include <core/common/statushandler/itf/handler.hpp>

#include "itf/envvarhandler.hpp"
#include "itf/instancestatusreceiver.hpp"
#include "itf/launcher.hpp"
#include "itf/sender.hpp"
#include "itf/storage.hpp"

#include "balancer.hpp"
#include "instancemanager.hpp"
#include "nodemanager.hpp"
#include "overrideenvvarsprocessor.hpp"
#include "runrequestsloader.hpp"

namespace aos::cm::launcher {

/** @addtogroup cm Communication Manager
 *  @{
 */

/**
 * Launcher class manages lifecycle of service instances.
 */
class Launcher : public LauncherItf,
                 public InstanceStatusReceiverItf,
                 public EnvVarHandlerItf,
                 private nodeinfoprovider::NodeInfoListenerItf,
                 private alerts::AlertsListenerItf,
                 private iamclient::SubjectsListenerItf,
                 private OverrideEnvVarsListenerItf {
public:
    /**
     * Initializes launcher object instance.
     *
     * @param allocator allocator to use for temporary objects.
     * @param config configuration.
     * @param nodeInfoProvider interface providing information about all unit nodes.
     * @param runner instance runner interface.
     * @param itemInfoProvider interface that provides local blob paths.
     * @param ociSpec OCI spec interface.
     * @param nodeConfigProvider node config provider interface.
     * @param storageState interface to manage storage and state partitions.
     * @param monitorProvider monitoring provider.
     * @param alertsProvider alerts provider.
     * @param identProvider ident provider.
     * @param gidValidator GID validator.
     * @param uidValidator UID validator.
     * @param storage storage interface.
     * @param sender sender interface.
     * @param statusHandler instance status handler.
     * @return Error.
     */
    Error Init(AllocatorItf& allocator, const Config& config, nodeinfoprovider::NodeInfoProviderItf& nodeInfoProvider,
        InstanceRunnerItf& runner, common::imagemanager::ItemInfoProviderItf& itemInfoProvider,
        oci::OCISpecItf& ociSpec, unitconfig::NodeConfigProviderItf& nodeConfigProvider,
        storagestate::StorageStateItf& storageState, MonitoringProviderItf& monitorProvider,
        alerts::AlertsProviderItf& alertsProvider, iamclient::IdentProviderItf& identProvider,
        IdentifierPoolValidator gidValidator, IdentifierPoolValidator uidValidator, StorageItf& storage,
        SenderItf& sender, aos::statushandler::HandlerItf& statusHandler);

    /**
     * Starts launcher instance.
     *
     * @return Error.
     */
    Error Start();

    /**
     * Stops launcher instance.
     */
    Error Stop();

    //
    // LauncherItf implementation
    //

    /**
     * Schedules and run instances.
     *
     * @param instances instances info.
     * @param[out] statuses instances statuses.
     * @return Error.
     */
    Error RunInstances(const Array<RunInstanceRequest>& instances, Array<InstanceStatus>& statuses) override;

    //
    // InstanceStatusProviderItf implementation
    //

    /**
     * Returns current statuses of running instances.
     *
     * @param statuses instances statuses.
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

    //
    // EnvVarHandlerItf implementation
    //

    /**
     * Overrides environment variables.
     *
     * @param envVars environment variables.
     * @return Error.
     */
    Error OverrideEnvVars(const OverrideEnvVarsRequest& envVars) override;

private:
    static constexpr auto cMaxNumInstanceStatusListeners = 8;

    void SendRunStatus();

    void UpdateInstanceStatuses();
    void NotifyInstancesStatusesChanged();
    void SyncStatusHandler(const Array<InstanceStatus>& statuses, const Array<StaticString<cIDLen>>& nodeIDs);
    void FailActivatingInstances();

    Error BalanceInstances(UniqueLock<Mutex>& lock, bool rebalance);

    void ProcessUpdate();
    void WaitProcessUpdates();
    bool ProcessRebalanceRequests();
    bool ProcessOverrideEnvVarsChange();
    void ResendUpdatedNodesInstances(UniqueLock<Mutex>& lock, bool doRebalance, bool forceResend);
    void WaitAllNodesConnected(UniqueLock<Mutex>& lock);

    void ProcessNotScheduledInstances();

    // InstanceStatusReceiverItf implementation
    Error OnInstanceStatusReceived(const InstanceStatus& status) override;
    Error OnNodeInstancesStatusesReceived(const String& nodeID, const Array<InstanceStatus>& statuses) override;

    // nodeinfoprovider::NodeInfoListenerItf implementation
    void OnNodeInfoChanged(const UnitNodeInfo& info) override;

    // alerts::AlertsListenerItf implementation
    Error OnAlertReceived(const AlertVariant& alert) override;

    // iamclient::SubjectsListenerItf implementation
    void SubjectsChanged(const Array<StaticString<cIDLen>>& subjects) override;

    // OverrideEnvVarsListenerItf implementation
    void OnOverrideEnvVarsChanged() override;

    // External dependencies
    AllocatorItf*                                                                     mAllocator {};
    Config                                                                            mConfig;
    StorageItf*                                                                       mStorage {};
    nodeinfoprovider::NodeInfoProviderItf*                                            mNodeInfoProvider {};
    iamclient::IdentProviderItf*                                                      mIdentProvider {};
    InstanceRunnerItf*                                                                mRunner {};
    unitconfig::NodeConfigProviderItf*                                                mNodeConfigProvider {};
    storagestate::StorageStateItf*                                                    mStorageState {};
    MonitoringProviderItf*                                                            mMonitorProvider {};
    alerts::AlertsProviderItf*                                                        mAlertsProvider {};
    SenderItf*                                                                        mSender {};
    aos::statushandler::HandlerItf*                                                   mStatusHandler {};
    StaticArray<instancestatusprovider::ListenerItf*, cMaxNumInstanceStatusListeners> mInstanceStatusListeners;

    // Managers
    RunRequestsLoader        mRunRequestsLoader {};
    InstanceManager          mInstanceManager {};
    NodeManager              mNodeManager {};
    ImageInfoProvider        mImageInfoProvider {};
    Balancer                 mBalancer {};
    OverrideEnvVarsProcessor mOverrideEnvVarsProcessor {};

    // Process update thread
    Thread<>                                        mWorkerThread;
    Mutex                                           mUpdateMutex;
    ConditionalVariable                             mProcessUpdatesCondVar;
    bool                                            mDisableProcessUpdates {};
    StaticArray<StaticString<cIDLen>, cMaxNumNodes> mUpdatedNodes;
    bool                                            mAlertReceived {};
    bool                                            mIsNodeInfoChanged {};
    Optional<SubjectArray>                          mNewSubjects;
    bool                                            mForceRebalance {};

    // Override environment variables
    bool mIsOverrideEnvVarsChanged {};

    // Misc
    StaticArray<InstanceStatus, cMaxNumInstances> mInstanceStatuses;
    StaticArray<InstanceStatus, cMaxNumInstances> mChangedInstanceStatuses;
    bool                                          mSyncStatusHandler {};
    Mutex                                         mListenersMutex;
    Mutex                                         mBalancingMutex;
    ConditionalVariable                           mAllNodesConnectedCondVar;
    bool                                          mIsRunning {};
};

/** @}*/

} // namespace aos::cm::launcher

#endif
