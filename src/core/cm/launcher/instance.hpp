/*
 * Copyright (C) 2025 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef AOS_CORE_CM_LAUNCHER_INSTANCE_HPP_
#define AOS_CORE_CM_LAUNCHER_INSTANCE_HPP_

#include <core/cm/storagestate/storagestate.hpp>

#include <core/common/instancestatusprovider/itf/instancestatusprovider.hpp>
#include <core/common/ocispec/itf/ocispec.hpp>
#include <core/common/types/monitoring.hpp>
#include <core/common/types/unitconfig.hpp>

#include "itf/storage.hpp"

#include "idpool.hpp"
#include "imageinfoprovider.hpp"
#include "nodeitf.hpp"
#include "storagestate.hpp"

namespace aos::cm::launcher {

/** @addtogroup cm Communication Manager
 *  @{
 */

/**
 * Base instance class.
 */
class Instance {
public:
    /**
     * Constructs instance.
     *
     * @param allocator instance allocator.
     * @param info instance information.
     * @param storage interface to persistent storage.
     * @param imageInfoProvider interface for retrieving service information from image.
     */
    Instance(
        AllocatorItf& allocator, const InstanceInfo& info, StorageItf& storage, ImageInfoProvider& imageInfoProvider);

    /**
     * Destructor.
     */
    virtual ~Instance() = default;

    /**
     * Initializes instance.
     *
     * @return Error.
     */
    virtual Error Init() = 0;

    /**
     * Loads image and (optionally) service configs for the specified manifest descriptor and caches pointers to them.
     *
     * @param imageDescriptor image descriptor.
     * @return Error.
     */
    Error LoadConfigs(const oci::IndexContentDescriptor& imageDescriptor);

    /**
     * Resets configs.
     */
    void ResetConfigs();

    /**
     * Returns instance information.
     *
     * @return const InstanceInfo&.
     */
    const InstanceInfo& GetInfo() const { return mInfo; }

    /**
     * Sets image index digest.
     *
     * @param digest image index digest.
     */
    void SetIndexDigest(const String& digest) { mInfo.mIndexDigest = digest; }

    /**
     * Sets priority.
     *
     * @param priority priority.
     */
    void SetPriority(size_t priority) { mInfo.mPriority = priority; }

    /**
     * Returns SM instance information.
     *
     * @return const aos::InstanceInfo&.
     */
    const aos::InstanceInfo& GetSMInfo() const { return mSMInfo; }

    /**
     * Returns instance status.
     *
     * @return const InstanceStatus&.
     */
    const InstanceStatus& GetStatus() const { return mStatus; }

    /**
     * Checks whether image is valid.
     *
     * @return bool.
     */
    bool IsImageValid();

    /**
     * Updates instance status.
     *
     * @param status new status.
     * @return Error.
     */
    Error UpdateStatus(const InstanceStatus& status);

    /**
     * Sets error state.
     *
     * @param err error object.
     * @param resetNodeID whether to reset node ID.
     */
    void SetError(const Error& err, bool resetNodeID = true);

    /**
     * Updates monitoring data.
     *
     * @param monitoringData monitoring data.
     */
    void UpdateMonitoringData(const MonitoringData& monitoringData);

    /**
     * Removes instance.
     *
     * @return Error.
     */
    virtual Error Remove() = 0;

    /**
     * Caches instance.
     *
     * @param disable disable instance.
     * @return Error.
     */
    virtual Error Cache(bool disable = false) = 0;

    /**
     * Checks whether available CPU fits instance requirements.
     *
     * @param availableCPU available CPU.
     * @param node node.
     * @return bool.
     */
    virtual bool IsAvailableCpuOk(size_t availableCPU, const NodeItf& node) = 0;

    /**
     * Checks whether available RAM fits instance requirements.
     *
     * @param availableRAM available RAM.
     * @param node node.
     * @return bool.
     */
    virtual bool IsAvailableRamOk(size_t availableRAM, const NodeItf& node) = 0;

    /**
     * Checks whether runtime type fits instance requirements.
     *
     * @param runtimeType runtime type.
     * @param runtimeID runtime identifier.
     * @return bool.
     */
    bool IsRuntimeTypeOk(const StaticString<cRuntimeTypeLen>& runtimeType, const StaticString<cIDLen>& runtimeID) const;

    /**
     * Checks whether platform fits instance requirements.
     *
     * @param platformInfo platform info.
     * @return bool.
     */
    bool IsPlatformOk(const PlatformInfo& platformInfo) const;

    /**
     * Checks whether node ID fits instance requirements.
     *
     * @param nodeID node ID.
     * @return bool.
     */
    bool IsNodeIDOk(const String& nodeID) const;

    /**
     * Checks whether node resources fit instance requirements.
     *
     * @param node node.
     * @return bool.
     */
    virtual bool AreNodeResourcesOk(const NodeItf& node) = 0;

    /**
     * Checks whether node labels fit instance requirements.
     *
     * @param nodeLabels node labels.
     * @return bool.
     */
    bool AreNodeLabelsOk(const LabelsArray& nodeLabels) const;

    /**
     * Returns balancing policy.
     *
     * @return BalancingPolicyEnum.
     */
    virtual oci::BalancingPolicyEnum GetBalancingPolicy() = 0;

    /**
     * Schedules instance on node.
     *
     * @param node node interface.
     * @param runtimeID runtime identifier.
     * @param[out] info preallocate instance info used as temporary location.
     * @return Error.
     */
    virtual Error Schedule(NodeItf& node, const String& runtimeID) = 0;

    /**
     * Loads SM instance info.
     *
     * @param node node interface.
     * @param runtimeID runtime identifier.
     * @return Error.
     */
    virtual Error LoadSMInfo(NodeItf& node, const String& runtimeID) = 0;

    /**
     * Overrides environment variables.
     *
     * @param envVars environment variables.
     * @return RetWithError<bool> true if env vars changed, false otherwise.
     */
    RetWithError<bool> OverrideEnvVars(const OverrideEnvVarsRequest& envVars);

protected:
    Error SetActive(const String& nodeID, const String& runtimeID);
    Error SetDefaultRuntimes();

    InstanceInfo&                     GetInstanceInfo() { return mInfo; }
    aos::InstanceInfo&                GetSMInstanceInfo() { return mSMInfo; }
    const MonitoringData&             GetMonitoringData() const { return mMonitoringData; }
    const UniquePtr<oci::ItemConfig>& GetItemConfig() const { return mItemConfig; }
    StorageItf&                       GetStorage() { return mStorage; }

private:
    InstanceInfo      mInfo;
    aos::InstanceInfo mSMInfo;
    InstanceStatus    mStatus;

    StorageItf&        mStorage;
    ImageInfoProvider& mImageInfoProvider;
    AllocatorItf&      mAllocator;

    MonitoringData mMonitoringData;

    UniquePtr<oci::ItemConfig>  mItemConfig;
    UniquePtr<oci::ImageConfig> mImageConfig;
};

/**
 * Component instances.
 */
class ComponentInstance : public Instance {
public:
    /**
     * Constructs component instance.
     *
     * @param allocator instance allocator.
     * @param info instance information.
     * @param storage interface to persistent storage.
     * @param imageInfoProvider interface for retrieving service information from image.
     */
    ComponentInstance(
        AllocatorItf& allocator, const InstanceInfo& info, StorageItf& storage, ImageInfoProvider& imageInfoProvider);

    /**
     * Initializes component instance.
     *
     * @return Error.
     */
    Error Init() override;

    /**
     * Removes component instance.
     *
     * @return Error.
     */
    Error Remove() override;

    /**
     * Caches component instance.
     *
     * @param disable disable instance.
     * @return Error.
     */
    Error Cache(bool disable = false) override;

    /**
     * Checks whether available CPU fits instance requirements.
     *
     * @param availableCPU available CPU.
     * @param node node.
     * @return bool.
     */
    bool IsAvailableCpuOk(size_t availableCPU, const NodeItf& node) override;

    /**
     * Checks whether available RAM fits instance requirements.
     *
     * @param availableRAM available RAM.
     * @param node node.
     * @return bool.
     */
    bool IsAvailableRamOk(size_t availableRAM, const NodeItf& node) override;

    /**
     * Checks whether node resources fit instance requirements.
     *
     * @param node node.
     * @return bool.
     */
    bool AreNodeResourcesOk(const NodeItf& node) override;

    /**
     * Returns balancing policy.
     *
     * @return BalancingPolicyEnum.
     */
    oci::BalancingPolicyEnum GetBalancingPolicy() override;

    /**
     * Schedules instance on node.
     *
     * @param node node interface.
     * @param runtimeID runtime identifier.
     * @param[out] info preallocate instance info used as temporary location.
     * @return Error.
     */
    Error Schedule(NodeItf& node, const String& runtimeID) override;

    /**
     * Loads SM instance info
     *
     * @param node node interface.
     * @param runtimeID runtime identifier.
     * @return Error.
     */
    Error LoadSMInfo(NodeItf& node, const String& runtimeID) override;
};

/**
 * Service instances.
 */
class ServiceInstance : public Instance {
public:
    /**
     * Constructs service instance.
     *
     * @param allocator instance allocator.
     * @param info instance information.
     * @param uidPool pool for managing user identifiers.
     * @param storage interface to persistent storage.
     * @param storageState interface for managing storage and state partitions.
     */
    ServiceInstance(AllocatorItf& allocator, const InstanceInfo& info, UIDPool& uidPool, GIDPool& gidPool,
        StorageItf& storage, StorageState& storageState, ImageInfoProvider& imageInfoProvider);

    /**
     * Initializes service instance.
     *
     * @return Error.
     */
    Error Init() override;

    /**
     * Removes service instance.
     *
     * @return Error.
     */
    Error Remove() override;

    /**
     * Caches service instance.
     *
     * @param disable disable instance.
     * @return Error.
     */
    Error Cache(bool disable = false) override;

    /**
     * Checks whether available CPU fits instance requirements.
     *
     * @param availableCPU available CPU.
     * @param node node.
     * @return bool.
     */
    bool IsAvailableCpuOk(size_t availableCPU, const NodeItf& node) override;

    /**
     * Checks whether available RAM fits instance requirements.
     *
     * @param availableRAM available RAM.
     * @param node node.
     * @return bool.
     */
    bool IsAvailableRamOk(size_t availableRAM, const NodeItf& node) override;

    /**
     * Checks whether node resources fit instance requirements.
     *
     * @param node node.
     * @return bool.
     */
    bool AreNodeResourcesOk(const NodeItf& node) override;

    /**
     * Returns balancing policy.
     *
     * @return BalancingPolicyEnum.
     */
    oci::BalancingPolicyEnum GetBalancingPolicy() override;

    /**
     * Schedules instance on node.
     *
     * @param node node interface.
     * @param runtimeID runtime identifier.
     * @param[out] info preallocate instance info used as temporary location.
     * @return Error.
     */
    Error Schedule(NodeItf& node, const String& runtimeID) override;

    /**
     * Loads SM instance info.
     *
     * @param node node interface.
     * @param runtimeID runtime identifier.
     * @return Error.
     */
    Error LoadSMInfo(NodeItf& node, const String& runtimeID) override;

private:
    static constexpr auto cDefaultResourceRation = 50.0;

    size_t GetRequestedCPU(const NodeItf& node);
    size_t GetRequestedRAM(const NodeItf& node);
    size_t GetReqStateSize(const NodeConfig& nodeConfig);
    size_t GetReqStorageSize(const NodeConfig& nodeConfig);

    size_t ClampResource(size_t value, const Optional<size_t>& quota) const;
    size_t GetReqCPUFromNodeConfig(const Optional<size_t>& quota, const Optional<ResourceRatios>& nodeRatios) const;
    size_t GetReqRAMFromNodeConfig(const Optional<size_t>& quota, const Optional<ResourceRatios>& nodeRatios) const;
    size_t GetReqStateFromNodeConfig(const Optional<size_t>& quota, const Optional<ResourceRatios>& nodeRatios) const;
    size_t GetReqStorageFromNodeConfig(const Optional<size_t>& quota, const Optional<ResourceRatios>& nodeRatios) const;

    Error ReserveRuntimeResources(NodeItf& node, const String& runtimeID);
    Error SetupStateStorage(const NodeConfig& nodeConfig, String& storagePath, String& statePath);

    UIDPool&      mUIDPool;
    GIDPool&      mGIDPool;
    StorageState& mStorageState;
};

/** @}*/

} // namespace aos::cm::launcher

#endif
