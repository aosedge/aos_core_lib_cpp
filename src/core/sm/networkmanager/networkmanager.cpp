/*
 * Copyright (C) 2024 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/common/tools/logger.hpp>
#include <core/common/tools/memory.hpp>

#include "networkmanager.hpp"

namespace aos::sm::networkmanager {

/***********************************************************************************************************************
 * Public
 **********************************************************************************************************************/

Error NetworkManager::Init(AllocatorItf& allocator, StorageItf& storage, BridgeNetworkItf& bridgeNet,
    FirewallItf& firewall, BandwidthItf& bandwidth, DNSNameItf& dnsName, TrafficMonitorItf& netMonitor,
    NamespaceManagerItf& netns, InterfaceManagerItf& netIf, crypto::RandomItf& random,
    InterfaceFactoryItf& netIfFactory, aos::networkmanager::NetworkProviderItf& networkProvider, const String& nodeID)
{
    LOG_DBG() << "Init network manager";

    mAllocator       = &allocator;
    mStorage         = &storage;
    mBridgeNetwork   = &bridgeNet;
    mFirewall        = &firewall;
    mBandwidth       = &bandwidth;
    mDNSName         = &dnsName;
    mNetMonitor      = &netMonitor;
    mNetns           = &netns;
    mNetIf           = &netIf;
    mRandom          = &random;
    mNetIfFactory    = &netIfFactory;
    mNetworkProvider = &networkProvider;
    mNodeID          = nodeID;

    auto instanceNetworkInfos = MakeUnique<StaticArray<InstanceNetworkInfo, cMaxNumInstances>>(mAllocator);
    if (!instanceNetworkInfos) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    if (auto err = mStorage->GetInstanceNetworksInfo(*instanceNetworkInfos); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    for (const auto& instanceNetworkInfo : *instanceNetworkInfos) {
        if (auto err = mInstanceNetworkInfos.Set(instanceNetworkInfo.mInstanceID, instanceNetworkInfo); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    }

    auto networkInfos = MakeUnique<StaticArray<NetworkInfo, cMaxNumOwners>>(mAllocator);
    if (!networkInfos) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    if (auto err = mStorage->GetNetworksInfo(*networkInfos); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    for (const auto& networkInfo : *networkInfos) {
        if (auto err = mNetworkProviders.Set(networkInfo.mNetworkID, networkInfo); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }

        if (auto err = mUnitNetworks.PushBack(networkInfo.mNetworkID); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    }

    return ErrorEnum::eNone;
}

NetworkManager::~NetworkManager()
{
    mRuntimeCache.Clear();

    for (const auto& networkID : mPhysicalNetworks) {
        auto it = mNetworkProviders.Find(networkID);
        if (it == mNetworkProviders.end()) {
            continue;
        }

        if (auto err = ClearNetwork(it->mSecond); !err.IsNone()) {
            LOG_ERR() << "Can't clear network" << Log::Field(err);
        }
    }
}

Error NetworkManager::Start()
{
    LOG_DBG() << "Start network manager";

    Error err;

    err = mFirewall->Start();
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    auto cleanupFirewall = DeferRelease(&err, [this](const Error* err) {
        if (!err->IsNone()) {
            if (auto errStop = mFirewall->Stop(); !errStop.IsNone()) {
                LOG_ERR() << "Failed to stop firewall" << Log::Field(errStop);
            }
        }
    });

    err = mNetMonitor->Start();
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    auto cleanupNetMonitor = DeferRelease(&err, [this](const Error* err) {
        if (!err->IsNone()) {
            if (auto errStop = mNetMonitor->Stop(); !errStop.IsNone()) {
                LOG_ERR() << "Failed to stop traffic monitor" << Log::Field(errStop);
            }
        }
    });

    err = RefreshUplinkInterface();
    if (!err.IsNone()) {
        return err;
    }

    err = RemoveFirewallOrphans();
    if (!err.IsNone()) {
        return err;
    }

    err = ReassertMasquerades();
    if (!err.IsNone()) {
        return err;
    }

    err = RemoveDNSOrphans();
    if (!err.IsNone()) {
        return err;
    }

    err = RestoreUnitNetworks();
    if (!err.IsNone()) {
        return err;
    }

    err = ReconcileInstances();
    if (!err.IsNone()) {
        return err;
    }

    err = RemoveIdleDNSServers();
    if (!err.IsNone()) {
        return err;
    }

    return ErrorEnum::eNone;
}

Error NetworkManager::Stop()
{
    LOG_DBG() << "Stop network manager";

    Error err;

    if (auto errStop = mNetMonitor->Stop(); !errStop.IsNone()) {
        err = AOS_ERROR_WRAP(errStop);
    }

    if (auto errStop = mFirewall->Stop(); !errStop.IsNone() && err.IsNone()) {
        err = AOS_ERROR_WRAP(errStop);
    }

    return err;
}

RetWithError<StaticString<cFilePathLen>> NetworkManager::GetNetnsPath(const String& instanceID) const
{
    LOG_DBG() << "Get network namespace path" << Log::Field("instanceID", instanceID);

    return mNetns->GetNetworkNamespacePath(instanceID);
}

Error NetworkManager::GetSystemTraffic(uint64_t& inputTraffic, uint64_t& outputTraffic) const
{
    LOG_DBG() << "Get system traffic";

    auto err = mNetMonitor->GetSystemTraffic(inputTraffic, outputTraffic);

    return AOS_ERROR_WRAP(err);
}

Error NetworkManager::GetInstanceTraffic(
    const String& instanceID, uint64_t& inputTraffic, uint64_t& outputTraffic) const
{
    LOG_DBG() << "Get instance traffic" << Log::Field("instanceID", instanceID);

    auto err = mNetMonitor->GetInstanceTraffic(instanceID, inputTraffic, outputTraffic);

    return AOS_ERROR_WRAP(err);
}

Error NetworkManager::SetTrafficPeriod(const TrafficPeriod& period)
{
    LOG_DBG() << "Set traffic period" << Log::Field("period", period);

    mNetMonitor->SetPeriod(period);

    return ErrorEnum::eNone;
}

Error NetworkManager::CreateInstanceNetwork(
    const String& instanceID, const String& networkID, const InstanceNetworkConfig& instanceNetworkParameters)
{
    LOG_DBG() << "Create instance network" << Log::Field("instanceID", instanceID)
              << Log::Field("networkID", networkID);

    {
        LockGuard lock {mMutex};

        if (mInstanceNetworkInfos.Find(instanceID) != mInstanceNetworkInfos.end()) {
            return ErrorEnum::eAlreadyExist;
        }

        if (auto err = mInstanceNetworkInfos.Emplace(instanceID); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }

        mInstanceNetworkInfos.Find(instanceID)->mSecond.mNetworkID = networkID;
    }

    Error err;

    auto rollbackCache = DeferRelease(&instanceID, [this, &err, &instanceNetworkParameters](const String* id) {
        if (!err.IsNone()) {
            LockGuard lock {mMutex};

            (void)mInstanceNetworkInfos.Remove(*id);
            TakeDeferredFirewallRules(instanceNetworkParameters.mInstanceIdent, nullptr);
        }
    });

    err = EnsureNodeNetwork(networkID);
    if (!err.IsNone()) {
        return err;
    }

    auto serviceData = MakeUnique<UpdateItemNetworkParams>(mAllocator);
    if (!serviceData) {
        err = AOS_ERROR_WRAP(ErrorEnum::eNoMemory);

        return err;
    }

    err = PrepareUpdateItemNetworkParams(instanceNetworkParameters, networkID, *serviceData);
    if (!err.IsNone()) {
        return err;
    }

    auto allocatedParams = MakeUnique<aos::InstanceNetworkAllocation>(mAllocator);
    if (!allocatedParams) {
        err = AOS_ERROR_WRAP(ErrorEnum::eNoMemory);

        return err;
    }

    err = mNetworkProvider->AllocateInstanceNetwork(
        instanceNetworkParameters.mInstanceIdent, networkID, mNodeID, *serviceData, *allocatedParams);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    auto rollbackAllocate = DeferRelease(
        &instanceNetworkParameters.mInstanceIdent, [this, &err](const InstanceIdent* ident) {
            if (!err.IsNone()) {
                if (auto errRelease = mNetworkProvider->ReleaseInstanceNetwork(*ident, mNodeID); !errRelease.IsNone()) {
                    LOG_ERR() << "Failed to release instance network on CM" << Log::Field("instanceIdent", *ident)
                              << Log::Field(errRelease);
                }
            }
        });

    auto info = MakeUnique<InstanceNetworkInfo>(
        mAllocator, instanceID, networkID, instanceNetworkParameters, *allocatedParams);
    if (!info) {
        err = AOS_ERROR_WRAP(ErrorEnum::eNoMemory);

        return err;
    }

    {
        LockGuard lock {mMutex};

        TakeDeferredFirewallRules(instanceNetworkParameters.mInstanceIdent, &info->mAllocatedParams);

        err = mInstanceNetworkInfos.Set(instanceID, *info);
        if (!err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    }

    err = mStorage->AddInstanceNetworkInfo(*info);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error NetworkManager::StartInstanceNetwork(const String& instanceID, const String& networkID)
{
    LOG_DBG() << "Start instance network" << Log::Field("instanceID", instanceID) << Log::Field("networkID", networkID);

    auto cachedInfo = MakeUnique<InstanceNetworkInfo>(mAllocator);
    if (!cachedInfo) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    {
        LockGuard lock {mMutex};

        auto itInfo = mInstanceNetworkInfos.Find(instanceID);
        if (itInfo == mInstanceNetworkInfos.end()) {
            return AOS_ERROR_WRAP(Error(ErrorEnum::eNotFound, "instance network info not found"));
        }

        if (itInfo->mSecond.mNetworkID != networkID) {
            return AOS_ERROR_WRAP(Error(ErrorEnum::eInvalidArgument, "networkID mismatch"));
        }

        if (itInfo->mSecond.mInstanceID.IsEmpty()) {
            return AOS_ERROR_WRAP(Error(ErrorEnum::eWrongState, "instance network is being created"));
        }

        *cachedInfo = itInfo->mSecond;
    }

    if (auto errCache = AddInstanceToCache(instanceID, networkID); !errCache.IsNone()) {
        return errCache;
    }

    Error err;

    auto cleanupCache = DeferRelease(&instanceID, [this, networkID, &err](const String* instanceID) {
        if (!err.IsNone()) {
            if (auto errRemove = RemoveInstanceFromCache(*instanceID, networkID); !errRemove.IsNone()) {
                LOG_ERR() << "Failed to remove instance from cache" << Log::Field("instanceID", *instanceID)
                          << Log::Field("networkID", networkID) << Log::Field(errRemove);
            }
        }
    });

    err = EnsureNodeNetworkPhysical(networkID);
    if (!err.IsNone()) {
        return err;
    }

    bool dnsServerCreated = false;

    Tie(dnsServerCreated, err) = EnsureDNSServer(networkID);
    if (!err.IsNone()) {
        return err;
    }

    auto cleanupDNSServer = DeferRelease(&instanceID, [this, networkID, dnsServerCreated, &err](const String* id) {
        if (!err.IsNone() && dnsServerCreated) {
            RemoveUnusedDNSServer(*id, networkID);
        }
    });

    err = AddInstanceToNetwork(instanceID, networkID, cachedInfo->mNetworkConfig, cachedInfo->mAllocatedParams);

    if (err.IsNone()) {
        LockGuard lock {mMutex};

        if (mBatchMode) {
            if (auto errBatch = mBatchEntries.PushBack({instanceID, networkID, BatchOp::eAdd}); !errBatch.IsNone()) {
                LOG_ERR() << "Failed to register batch entry" << Log::Field("instanceID", instanceID)
                          << Log::Field(errBatch);
            }
        }
    }

    return err;
}

Error NetworkManager::GetResolvServers(const String& instanceID, Array<StaticString<cIPLen>>& servers) const
{
    StaticString<cIDLen> networkID;
    StaticString<cIPLen> bridgeIP;
    auto                 dns = MakeUnique<StaticArray<StaticString<cIPLen>, cMaxNumDNSServers>>(mAllocator);
    if (!dns) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    {
        LockGuard lock {mMutex};

        auto it = mInstanceNetworkInfos.Find(instanceID);
        if (it == mInstanceNetworkInfos.end()) {
            return AOS_ERROR_WRAP(Error(ErrorEnum::eNotFound, "instance network info not found"));
        }

        networkID = it->mSecond.mNetworkID;
        *dns      = it->mSecond.mAllocatedParams.mDNSServers;

        if (auto np = mNetworkProviders.Find(networkID); np != mNetworkProviders.end()) {
            bridgeIP = np->mSecond.mIP;
        }
    }

    // Per-bridge dnsmasq listens on the bridge IP - make it the primary resolver.
    if (!bridgeIP.IsEmpty()) {
        if (auto err = servers.PushBack(bridgeIP); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    }

    for (const auto& server : *dns) {
        if (servers.Find(server) == servers.end()) {
            if (auto err = servers.PushBack(server); !err.IsNone()) {
                return AOS_ERROR_WRAP(err);
            }
        }
    }

    if (servers.IsEmpty()) {
        if (auto err = servers.EmplaceBack("8.8.8.8"); !err.IsNone()) { // NOSONAR cpp:S1313 - public DNS fallback
            return AOS_ERROR_WRAP(err);
        }
    }

    return ErrorEnum::eNone;
}

Error NetworkManager::GetHosts(const String& instanceID, Array<Host>& hosts) const
{
    StaticString<cIDLen>       networkID;
    StaticString<cIPLen>       instanceIP;
    StaticString<cHostNameLen> hostname;
    auto                       customHosts = MakeUnique<StaticArray<Host, cMaxNumHosts>>(mAllocator);
    if (!customHosts) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    {
        LockGuard lock {mMutex};

        auto it = mInstanceNetworkInfos.Find(instanceID);
        if (it == mInstanceNetworkInfos.end()) {
            return AOS_ERROR_WRAP(Error(ErrorEnum::eNotFound, "instance network info not found"));
        }

        networkID    = it->mSecond.mNetworkID;
        instanceIP   = it->mSecond.mAllocatedParams.mIP;
        hostname     = it->mSecond.mNetworkConfig.mHostname;
        *customHosts = it->mSecond.mNetworkConfig.mHosts;
    }

    if (auto err = hosts.EmplaceBack("127.0.0.1", "localhost"); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto err = hosts.EmplaceBack("::1", "localhost ip6-localhost ip6-loopback"); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    StaticString<cHostNameLen> ownHosts {networkID};

    if (!hostname.IsEmpty()) {
        (void)ownHosts.Append(" ").Append(hostname);
    }

    if (auto err = hosts.EmplaceBack(instanceIP, ownHosts); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    for (const auto& host : *customHosts) {
        if (auto err = hosts.PushBack(host); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    }

    return ErrorEnum::eNone;
}

Error NetworkManager::StopInstanceNetwork(const String& instanceID, const String& networkID)
{
    LOG_DBG() << "Stop instance network" << Log::Field("instanceID", instanceID) << Log::Field("networkID", networkID);

    {
        LockGuard lock {mMutex};

        auto itInfo = mInstanceNetworkInfos.Find(instanceID);
        if (itInfo != mInstanceNetworkInfos.end() && itInfo->mSecond.mNetworkID != networkID) {
            return AOS_ERROR_WRAP(Error(ErrorEnum::eInvalidArgument, "networkID mismatch"));
        }
    }

    if (auto err = IsInstanceInNetwork(instanceID, networkID); !err.IsNone()) {
        LOG_DBG() << "Instance not found in network";

        return ErrorEnum::eNone;
    }

    Error err;

    if (auto errStop = mNetMonitor->StopInstanceMonitoring(instanceID); !errStop.IsNone() && err.IsNone()) {
        err = errStop;
    }

    if (auto errDelete = DeleteInstanceNetworkConfig(instanceID, networkID); !errDelete.IsNone() && err.IsNone()) {
        err = errDelete;
    }

    {
        LockGuard lock {mMutex};

        if (mBatchMode) {
            if (auto errBatch = mBatchEntries.PushBack({instanceID, networkID, BatchOp::eRemove}); !errBatch.IsNone()) {
                LOG_ERR() << "Failed to register batch entry" << Log::Field("instanceID", instanceID)
                          << Log::Field(errBatch);
            }
        }
    }

    if (auto errRemove = RemoveInstanceFromCache(instanceID, networkID); !errRemove.IsNone() && err.IsNone()) {
        err = errRemove;
    }

    {
        LockGuard lock {mMutex};

        if (auto network = mRuntimeCache.Find(networkID);
            network != mRuntimeCache.end() && !network->mSecond.IsEmpty()) {
            return err;
        }

        if (mUnitNetworks.Contains(networkID)) {
            LOG_DBG() << "Last running instance on unit network, removing DNS server"
                      << Log::Field("networkID", networkID);

            if (auto errRemove = RemoveDNSServer(networkID); !errRemove.IsNone()) {
                LOG_WRN() << "Failed to remove DNS server" << Log::Field("networkID", networkID)
                          << Log::Field(errRemove);
            }

            return err;
        }

        auto it = mNetworkProviders.Find(networkID);
        if (it != mNetworkProviders.end()) {
            LOG_DBG() << "Last running instance on network, clearing physical network"
                      << Log::Field("networkID", networkID);

            if (auto errClear = ClearNetwork(it->mSecond); !errClear.IsNone()) {
                LOG_WRN() << "Failed to clear network" << Log::Field("networkID", networkID) << Log::Field(errClear);
            } else {
                (void)mPhysicalNetworks.Remove(networkID);
            }
        }
    }

    return err;
}

Error NetworkManager::ReleaseInstanceNetwork(const String& instanceID, const String& networkID)
{
    LOG_DBG() << "Release instance network" << Log::Field("instanceID", instanceID)
              << Log::Field("networkID", networkID);

    InstanceIdent instanceIdent;
    bool          found = false;

    {
        LockGuard lock {mMutex};

        if (auto network = mRuntimeCache.Find(networkID);
            network != mRuntimeCache.end() && network->mSecond.Find(instanceID) != network->mSecond.end()) {
            return AOS_ERROR_WRAP(Error(ErrorEnum::eInvalidArgument, "instance is still running, call Stop first"));
        }

        auto itInfo = mInstanceNetworkInfos.Find(instanceID);
        if (itInfo != mInstanceNetworkInfos.end()) {
            if (itInfo->mSecond.mNetworkID != networkID) {
                return AOS_ERROR_WRAP(Error(ErrorEnum::eInvalidArgument, "networkID mismatch"));
            }

            if (itInfo->mSecond.mInstanceID.IsEmpty()) {
                return AOS_ERROR_WRAP(Error(ErrorEnum::eWrongState, "instance network is being created"));
            }

            instanceIdent = itInfo->mSecond.mNetworkConfig.mInstanceIdent;
            found         = true;
            (void)mInstanceNetworkInfos.Remove(instanceID);
            (void)mUnappliedFirewalls.Remove(instanceID);
        }
    }

    if (auto err = mStorage->RemoveInstanceNetworkInfo(instanceID); !err.IsNone()) {
        LOG_WRN() << "Failed to remove instance network info" << Log::Field("instanceID", instanceID)
                  << Log::Field(err);
    }

    if (found) {
        if (auto err = mNetworkProvider->ReleaseInstanceNetwork(instanceIdent, mNodeID); !err.IsNone()) {
            LOG_WRN() << "Failed to release instance network on CM" << Log::Field("instanceID", instanceID)
                      << Log::Field(err);
        }
    }

    RemoveNodeNetworkIfUnused(networkID);

    return ErrorEnum::eNone;
}

Error NetworkManager::BeginBatch()
{
    Error err;

    {
        LockGuard lock {mMutex};

        mBatchEntries.Clear();
        mBatchMode = true;
    }

    auto cleanupBatchMode = DeferRelease(this, [&err](NetworkManager* self) {
        if (!err.IsNone()) {
            LockGuard lock {self->mMutex};

            self->mBatchMode = false;
        }
    });

    err = mStorage->BeginTransaction();
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    auto cleanupStorage = DeferRelease(this, [&err](NetworkManager* self) {
        if (!err.IsNone()) {
            if (auto rollbackErr = self->mStorage->RollbackTransaction(); !rollbackErr.IsNone()) {
                LOG_ERR() << "Failed to rollback transaction" << Log::Field(rollbackErr);
            }
        }
    });

    err = mFirewall->BeginBatch();
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    auto cleanupFirewall = DeferRelease(this, [&err](NetworkManager* self) {
        if (!err.IsNone()) {
            if (auto abortErr = self->mFirewall->AbortBatch(); !abortErr.IsNone()) {
                LOG_ERR() << "Failed to abort firewall batch" << Log::Field(abortErr);
            }
        }
    });

    err = mNetMonitor->BeginBatch();
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error NetworkManager::FlushBatch(Array<StaticString<cIDLen>>& failedInstanceIDs)
{
    failedInstanceIDs.Clear();

    if (auto err = mFirewall->FlushBatch(); !err.IsNone()) {
        LOG_ERR() << "Failed to flush firewall batch" << Log::Field(err);

        if (auto abortErr = mNetMonitor->AbortBatch(); !abortErr.IsNone()) {
            LOG_ERR() << "Failed to abort traffic monitor batch" << Log::Field(abortErr);
        }

        if (auto rollbackErr = mStorage->RollbackTransaction(); !rollbackErr.IsNone()) {
            LOG_ERR() << "Failed to rollback transaction" << Log::Field(rollbackErr);
        }

        ReapplyBatchEntries(failedInstanceIDs);
        ClearBatchState();

        return ErrorEnum::eNone;
    }

    if (auto err = mNetMonitor->FlushBatch(); !err.IsNone()) {
        LOG_ERR() << "Failed to flush traffic monitor batch" << Log::Field(err);

        if (auto revertErr = mFirewall->Revert(); !revertErr.IsNone()) {
            LOG_ERR() << "Failed to revert firewall" << Log::Field(revertErr);
        }

        if (auto rollbackErr = mStorage->RollbackTransaction(); !rollbackErr.IsNone()) {
            LOG_ERR() << "Failed to rollback transaction" << Log::Field(rollbackErr);
        }

        ReapplyBatchEntries(failedInstanceIDs);
        ClearBatchState();

        return ErrorEnum::eNone;
    }

    if (auto err = mStorage->CommitTransaction(); !err.IsNone()) {
        LOG_ERR() << "Failed to commit batch transaction" << Log::Field(err);

        if (auto revertErr = mFirewall->Revert(); !revertErr.IsNone()) {
            LOG_ERR() << "Failed to revert firewall" << Log::Field(revertErr);
        }

        if (auto revertErr = mNetMonitor->Revert(); !revertErr.IsNone()) {
            LOG_ERR() << "Failed to revert traffic monitor" << Log::Field(revertErr);
        }

        if (auto rollbackErr = mStorage->RollbackTransaction(); !rollbackErr.IsNone()) {
            LOG_ERR() << "Failed to rollback transaction" << Log::Field(rollbackErr);
        }

        for (const auto& entry : mBatchEntries) {
            if (auto pushErr = failedInstanceIDs.PushBack(entry.mInstanceID); !pushErr.IsNone()) {
                LOG_ERR() << "Failed to store failed instance ID" << Log::Field("instanceID", entry.mInstanceID)
                          << Log::Field(pushErr);
            }
        }
    }

    ClearBatchState();

    return ErrorEnum::eNone;
}

void NetworkManager::ReapplyBatchEntries(Array<StaticString<cIDLen>>& failedInstanceIDs)
{
    for (const auto& entry : mBatchEntries) {
        if (auto err = ReapplyInstancePolicy(entry); !err.IsNone()) {
            LOG_ERR() << "Failed to reapply instance policy" << Log::Field("instanceID", entry.mInstanceID)
                      << Log::Field(err);

            (void)failedInstanceIDs.PushBack(entry.mInstanceID);
        }
    }
}

void NetworkManager::ClearBatchState()
{
    LockGuard lock {mMutex};

    mBatchMode = false;
    mBatchEntries.Clear();
}

Error NetworkManager::ReapplyInstancePolicy(const BatchEntry& entry)
{
    if (entry.mOp == BatchOp::eRemove) {
        Error err;

        if (auto errFW = mFirewall->RemoveInstance(entry.mInstanceID); !errFW.IsNone()) {
            err = errFW;
        }

        if (auto errTR = mNetMonitor->StopInstanceMonitoring(entry.mInstanceID); !errTR.IsNone() && err.IsNone()) {
            err = errTR;
        }

        return err;
    }

    auto info = MakeUnique<InstanceNetworkInfo>(mAllocator);
    if (!info) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    {
        LockGuard lock {mMutex};

        auto it = mInstanceNetworkInfos.Find(entry.mInstanceID);
        if (it == mInstanceNetworkInfos.end()) {
            return AOS_ERROR_WRAP(Error(ErrorEnum::eNotFound, "instance network info not found"));
        }

        *info = it->mSecond;
    }

    auto firewallParams = MakeUnique<InstanceFirewallParams>(mAllocator);
    if (!firewallParams) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    if (auto err = PrepareInstanceFirewallParams(info->mNetworkConfig, info->mAllocatedParams, *firewallParams);
        !err.IsNone()) {
        return err;
    }

    Error err;

    err = mFirewall->AddInstance(entry.mInstanceID, *firewallParams);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    auto cleanupFirewall = DeferRelease(this, [&err, &entry](NetworkManager* self) {
        if (!err.IsNone()) {
            if (auto errRemove = self->mFirewall->RemoveInstance(entry.mInstanceID); !errRemove.IsNone()) {
                LOG_ERR() << "Failed to remove firewall instance on rollback"
                          << Log::Field("instanceID", entry.mInstanceID) << Log::Field(errRemove);
            }
        }
    });

    err = mNetMonitor->StartInstanceMonitoring(entry.mInstanceID, info->mAllocatedParams.mIP,
        info->mNetworkConfig.mDownloadLimit, info->mNetworkConfig.mUploadLimit);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    auto cleanupMonitoring = DeferRelease(this, [&err, &entry](NetworkManager* self) {
        if (!err.IsNone()) {
            if (auto errStop = self->mNetMonitor->StopInstanceMonitoring(entry.mInstanceID); !errStop.IsNone()) {
                LOG_ERR() << "Failed to stop instance monitoring on rollback"
                          << Log::Field("instanceID", entry.mInstanceID) << Log::Field(errStop);
            }
        }
    });

    err = mStorage->UpdateInstanceNetworkInfo(*info);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error NetworkManager::PrepareUpdateItemNetworkParams(
    const InstanceNetworkConfig& params, const String& networkID, UpdateItemNetworkParams& serviceData) const
{
    serviceData.mExposedPorts       = params.mExposedPorts;
    serviceData.mAllowedConnections = params.mAllowedConnections;

    if (!params.mHostname.IsEmpty()) {
        if (auto err = serviceData.mHosts.PushBack(params.mHostname); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    }

    if (!params.mInstanceIdent.mItemID.IsEmpty() && !params.mInstanceIdent.mSubjectID.IsEmpty()) {
        StaticString<cHostNameLen> host;

        (void)host.Format("%d.%s.%s", params.mInstanceIdent.mInstance, params.mInstanceIdent.mSubjectID.CStr(),
            params.mInstanceIdent.mItemID.CStr());

        if (auto err = serviceData.mHosts.PushBack(host); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }

        (void)host.Format("%d.%s.%s.%s", params.mInstanceIdent.mInstance, params.mInstanceIdent.mSubjectID.CStr(),
            params.mInstanceIdent.mItemID.CStr(), networkID.CStr());

        if (auto err = serviceData.mHosts.PushBack(host); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }

        if (params.mInstanceIdent.mInstance == 0) {
            (void)host.Format("%s.%s", params.mInstanceIdent.mSubjectID.CStr(), params.mInstanceIdent.mItemID.CStr());

            if (auto err = serviceData.mHosts.PushBack(host); !err.IsNone()) {
                return AOS_ERROR_WRAP(err);
            }

            (void)host.Format("%s.%s.%s", params.mInstanceIdent.mSubjectID.CStr(), params.mInstanceIdent.mItemID.CStr(),
                networkID.CStr());

            if (auto err = serviceData.mHosts.PushBack(host); !err.IsNone()) {
                return AOS_ERROR_WRAP(err);
            }
        }
    }

    return ErrorEnum::eNone;
}

/***********************************************************************************************************************
 * Private
 **********************************************************************************************************************/

Error NetworkManager::EnsureNodeNetwork(const String& networkID)
{
    LockGuard nodeNetworkLock {mNodeNetworkMutex};

    {
        LockGuard lock {mMutex};

        if (mNetworkProviders.Find(networkID) != mNetworkProviders.end()) {
            return ErrorEnum::eNone;
        }
    }

    LOG_DBG() << "Node network not found, requesting from CM" << Log::Field("networkID", networkID);

    aos::NetworkParams nodeNetParams;

    if (auto err = mNetworkProvider->GetNodeNetworkParams(networkID, mNodeID, nodeNetParams); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    LockGuard lock {mMutex};

    if (mNetworkProviders.Find(networkID) != mNetworkProviders.end()) {
        return ErrorEnum::eNone;
    }

    StaticString<cInterfaceLen> vlanIfName;

    if (auto err = GenerateUniqueIfName(vlanIfName, cVlanIfPrefix,
            [this](const String& ifName) {
                return mNetworkProviders.FindIf([&](const auto& network) {
                    return network.mSecond.mVlanIfName == ifName;
                }) == mNetworkProviders.end();
            });
        !err.IsNone()) {
        return err;
    }

    StaticString<cInterfaceLen> bridgeIfName;

    if (auto err = GenerateUniqueIfName(bridgeIfName, cBridgePrefix,
            [this](const String& ifName) {
                return mNetworkProviders.FindIf([&](const auto& network) {
                    return network.mSecond.mBridgeIfName == ifName;
                }) == mNetworkProviders.end();
            });
        !err.IsNone()) {
        return err;
    }

    NetworkInfo networkInfo;
    networkInfo.mNetworkID    = nodeNetParams.mNetworkID;
    networkInfo.mSubnet       = nodeNetParams.mSubnet;
    networkInfo.mIP           = nodeNetParams.mIP;
    networkInfo.mVlanID       = nodeNetParams.mVlanID;
    networkInfo.mVlanIfName   = vlanIfName;
    networkInfo.mBridgeIfName = bridgeIfName;

    if (auto err = mStorage->AddNetworkInfo(networkInfo); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto err = mNetworkProviders.Set(networkID, networkInfo); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error NetworkManager::AddInstanceToNetwork(const String& instanceID, const String& networkID,
    const InstanceNetworkConfig& networkConfig, const aos::InstanceNetworkAllocation& networkParams)
{
    LOG_DBG() << "Add instance to network" << Log::Field("instanceID", instanceID)
              << Log::Field("networkID", networkID);

    Error err;

    err = mNetns->CreateNetworkNamespace(instanceID);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    auto cleanupNetworkNamespace = DeferRelease(&instanceID, [this, &err](const String* instanceID) {
        if (!err.IsNone()) {
            if (auto errDelNetNs = mNetns->DeleteNetworkNamespace(*instanceID); !errDelNetNs.IsNone()) {
                LOG_ERR() << "Failed to delete network namespace" << Log::Field("instanceID", *instanceID)
                          << Log::Field(errDelNetNs);
            }
        }
    });

    auto hosts = MakeUnique<StaticArray<StaticString<cHostNameLen>, cMaxNumHosts>>(mAllocator);
    if (!hosts) {
        err = AOS_ERROR_WRAP(ErrorEnum::eNoMemory);

        return err;
    }

    err = PrepareHosts(instanceID, networkID, networkConfig, *hosts);
    if (!err.IsNone()) {
        return err;
    }

    StaticString<cFilePathLen> netNSPath;

    Tie(netNSPath, err) = GetNetnsPath(instanceID);
    if (!err.IsNone()) {
        return err;
    }

    auto bridgeParams = MakeUnique<BridgeParams>(mAllocator);
    if (!bridgeParams) {
        err = AOS_ERROR_WRAP(ErrorEnum::eNoMemory);

        return err;
    }

    err = PrepareBridgeParams(networkID, networkParams, *bridgeParams);
    if (!err.IsNone()) {
        return err;
    }

    bridgeParams->mNetNSPath = netNSPath;

    BridgeAttachResult attachResult;

    err = mBridgeNetwork->Attach(instanceID, *bridgeParams, attachResult);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    auto cleanupBridge = DeferRelease(&instanceID, [this, &bridgeParams, &err](const String* id) {
        if (!err.IsNone()) {
            if (auto errDetach = mBridgeNetwork->Detach(*id, bridgeParams->mBridgeIfName); !errDetach.IsNone()) {
                LOG_ERR() << "Failed to detach bridge" << Log::Field("instanceID", *id) << Log::Field(errDetach);
            }
        }
    });

    err = ConfigureInstanceNetwork(
        instanceID, networkID, networkConfig, networkParams, *hosts, attachResult.mHostIfName);
    if (!err.IsNone()) {
        return err;
    }

    LOG_DBG() << "Instance added to network" << Log::Field("instanceID", instanceID)
              << Log::Field("networkID", networkID);

    return ErrorEnum::eNone;
}

Error NetworkManager::ConfigureInstanceNetwork(const String& instanceID, const String& networkID,
    const InstanceNetworkConfig& networkConfig, const aos::InstanceNetworkAllocation& networkParams,
    const Array<StaticString<cHostNameLen>>& hosts, const String& hostIfName)
{
    Error err;

    err = AddInstanceFirewall(instanceID, networkConfig, networkParams);
    if (!err.IsNone()) {
        return err;
    }

    auto cleanupFirewall = DeferRelease(&instanceID, [this, &err](const String* id) {
        if (!err.IsNone()) {
            if (auto errRemove = mFirewall->RemoveInstance(*id); !errRemove.IsNone()) {
                LOG_ERR() << "Failed to remove firewall instance" << Log::Field("instanceID", *id)
                          << Log::Field(errRemove);
            }
        }
    });

    bool bandwidthApplied = false;

    err = ApplyInstanceBandwidth(hostIfName, networkConfig, bandwidthApplied);
    if (!err.IsNone()) {
        return err;
    }

    auto cleanupBandwidth = DeferRelease(&hostIfName, [this, &err, bandwidthApplied](const String* ifName) {
        if (!err.IsNone() && bandwidthApplied) {
            if (auto errClear = mBandwidth->Clear(*ifName); !errClear.IsNone()) {
                LOG_ERR() << "Failed to clear bandwidth" << Log::Field("ifName", *ifName) << Log::Field(errClear);
            }
        }
    });

    DNSServerItf* dnsServer = nullptr;

    err = AddInstanceDNSHost(instanceID, networkID, networkParams, hosts, dnsServer);
    if (!err.IsNone()) {
        return err;
    }

    auto cleanupDNSHost = DeferRelease(&instanceID, [dnsServer, &err](const String* id) {
        if (!err.IsNone()) {
            if (auto errRemove = dnsServer->RemoveHost(*id); !errRemove.IsNone()) {
                LOG_ERR() << "Failed to remove DNS host" << Log::Field("instanceID", *id) << Log::Field(errRemove);
            }
        }
    });

    err = StartInstanceMonitoring(instanceID, networkID, networkConfig, networkParams, hosts, hostIfName);
    if (!err.IsNone()) {
        return err;
    }

    return ErrorEnum::eNone;
}

Error NetworkManager::StartInstanceMonitoring(const String& instanceID, const String& networkID,
    const InstanceNetworkConfig& networkConfig, const aos::InstanceNetworkAllocation& networkParams,
    const Array<StaticString<cHostNameLen>>& hosts, const String& hostIfName)
{
    Error err;

    err = mNetMonitor->StartInstanceMonitoring(
        instanceID, networkParams.mIP, networkConfig.mDownloadLimit, networkConfig.mUploadLimit);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    auto cleanupMonitoring = DeferRelease(&instanceID, [this, &err](const String* id) {
        if (!err.IsNone()) {
            if (auto errStop = mNetMonitor->StopInstanceMonitoring(*id); !errStop.IsNone()) {
                LOG_ERR() << "Failed to stop instance monitoring on rollback" << Log::Field("instanceID", *id)
                          << Log::Field(errStop);
            }
        }
    });

    // resolv.conf / hosts are no longer written here; the caller fetches the
    // data via GetResolvServers/GetHosts and writes the files at its own paths.

    err = UpdateInstanceNetworkCache(instanceID, networkID, hosts);
    if (!err.IsNone()) {
        return err;
    }

    err = StoreInstanceHostIfName(instanceID, hostIfName);
    if (!err.IsNone()) {
        return err;
    }

    return ErrorEnum::eNone;
}

Error NetworkManager::AddInstanceFirewall(const String& instanceID, const InstanceNetworkConfig& networkConfig,
    const aos::InstanceNetworkAllocation& networkParams)
{
    auto firewallParams = MakeUnique<InstanceFirewallParams>(mAllocator);
    if (!firewallParams) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    if (auto err = PrepareInstanceFirewallParams(networkConfig, networkParams, *firewallParams); !err.IsNone()) {
        return err;
    }

    if (auto err = mFirewall->AddInstance(instanceID, *firewallParams); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error NetworkManager::ApplyInstanceBandwidth(
    const String& hostIfName, const InstanceNetworkConfig& networkConfig, bool& bandwidthApplied)
{
    auto bandwidthParams = MakeUnique<BandwidthParams>(mAllocator);
    if (!bandwidthParams) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    if (auto err = PrepareBandwidthParams(networkConfig, *bandwidthParams); !err.IsNone()) {
        return err;
    }

    if (auto err = mBandwidth->Apply(hostIfName, *bandwidthParams); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    bandwidthApplied = bandwidthParams->mIngressRate > 0 || bandwidthParams->mEgressRate > 0;

    return ErrorEnum::eNone;
}

Error NetworkManager::AddInstanceDNSHost(const String& instanceID, const String& networkID,
    const aos::InstanceNetworkAllocation& networkParams, const Array<StaticString<cHostNameLen>>& hosts,
    DNSServerItf*& dnsServer)
{
    {
        LockGuard lock {mMutex};

        auto it = mDNSServers.Find(networkID);
        if (it == mDNSServers.end()) {
            return AOS_ERROR_WRAP(Error(ErrorEnum::eNotFound, "DNS server not found"));
        }

        dnsServer = it->mSecond;
    }

    auto dnsParams = MakeUnique<DNSAliasesParams>(mAllocator);
    if (!dnsParams) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    if (auto err = PrepareDNSAliasesParams(networkParams, hosts, *dnsParams); !err.IsNone()) {
        return err;
    }

    if (auto err = dnsServer->AddHost(instanceID, *dnsParams); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error NetworkManager::StoreInstanceHostIfName(const String& instanceID, const String& hostIfName)
{
    auto info = MakeUnique<InstanceNetworkInfo>(mAllocator);
    if (!info) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    {
        LockGuard lock {mMutex};

        auto it = mInstanceNetworkInfos.Find(instanceID);
        if (it == mInstanceNetworkInfos.end()) {
            return AOS_ERROR_WRAP(ErrorEnum::eNotFound);
        }

        *info = it->mSecond;
    }

    info->mHostIfName = hostIfName;

    if (auto err = mStorage->UpdateInstanceNetworkInfo(*info); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    LockGuard lock {mMutex};

    if (auto it = mInstanceNetworkInfos.Find(instanceID); it != mInstanceNetworkInfos.end()) {
        it->mSecond.mHostIfName = hostIfName;
    }

    return ErrorEnum::eNone;
}

Error NetworkManager::EnsureNodeNetworkPhysical(const String& networkID)
{
    LockGuard lock {mMutex};

    if (mPhysicalNetworks.Find(networkID) != mPhysicalNetworks.end()) {
        return ErrorEnum::eNone;
    }

    auto it = mNetworkProviders.Find(networkID);
    if (it == mNetworkProviders.end()) {
        return AOS_ERROR_WRAP(Error(ErrorEnum::eNotFound, "network info not found"));
    }

    if (auto err = CreateNetwork(it->mSecond); !err.IsNone()) {
        return err;
    }

    if (auto err = mPhysicalNetworks.PushBack(networkID); !err.IsNone()) {
        if (auto clearErr = ClearNetwork(it->mSecond); !clearErr.IsNone()) {
            LOG_ERR() << "Can't clear network after push failure" << Log::Field(AOS_ERROR_WRAP(clearErr));
        }

        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

void NetworkManager::RemoveNodeNetworkIfUnused(const String& networkID)
{
    LockGuard nodeNetworkLock {mNodeNetworkMutex};

    {
        LockGuard lock {mMutex};

        auto it = mNetworkProviders.Find(networkID);
        if (it == mNetworkProviders.end()) {
            return;
        }

        if (IsNodeNetworkInUse(networkID)) {
            LOG_DBG() << "Node network is still in use" << Log::Field("networkID", networkID);

            return;
        }

        if (mUnitNetworks.Contains(networkID)) {
            LOG_DBG() << "Keep unit network" << Log::Field("networkID", networkID);

            return;
        }

        if (mPhysicalNetworks.Contains(networkID)) {
            if (auto err = ClearNetwork(it->mSecond); !err.IsNone()) {
                LOG_WRN() << "Failed to clear network" << Log::Field("networkID", networkID) << Log::Field(err);
            }

            (void)mPhysicalNetworks.Remove(networkID);
        }

        (void)mNetworkProviders.Remove(networkID);
    }

    LOG_DBG() << "Release node network" << Log::Field("networkID", networkID);

    if (auto err = mStorage->RemoveNetworkInfo(networkID); !err.IsNone()) {
        LOG_WRN() << "Failed to remove network info from storage" << Log::Field("networkID", networkID)
                  << Log::Field(err);
    }

    if (auto err = mNetworkProvider->ReleaseNodeNetwork(networkID, mNodeID); !err.IsNone()) {
        LOG_WRN() << "Failed to release node network on CM" << Log::Field("networkID", networkID) << Log::Field(err);
    }
}

bool NetworkManager::IsNodeNetworkInUse(const String& networkID) const
{
    if (mInstanceNetworkInfos.ContainsIf(
            [&networkID](const auto& item) { return item.mSecond.mNetworkID == networkID; })) {
        return true;
    }

    auto network = mRuntimeCache.Find(networkID);

    return network != mRuntimeCache.end() && !network->mSecond.IsEmpty();
}

Error NetworkManager::DeleteInstanceNetworkConfig(const String& instanceID, const String& networkID)
{
    StaticString<cInterfaceLen> hostIfName;
    DNSServerItf*               dnsServer    = nullptr;
    bool                        hasBandwidth = false;

    {
        LockGuard lock {mMutex};

        if (auto it = mDNSServers.Find(networkID); it != mDNSServers.end()) {
            dnsServer = it->mSecond;
        }

        if (auto it = mInstanceNetworkInfos.Find(instanceID); it != mInstanceNetworkInfos.end()) {
            hostIfName   = it->mSecond.mHostIfName;
            hasBandwidth = it->mSecond.mNetworkConfig.mIngressKbit > 0 || it->mSecond.mNetworkConfig.mEgressKbit > 0;
        } else {
            LOG_WRN() << "Instance network info not found for cleanup" << Log::Field("instanceID", instanceID);
        }
    }

    Error err;

    if (!hostIfName.IsEmpty()) {
        err = RemoveInstanceInterfaceConfig(instanceID, networkID, hostIfName, dnsServer, hasBandwidth);

        // The host veth is intentionally NOT detached here. DeleteNetworkNamespace
        // below drops the instance netns (lazy umount); the kernel then reaps the
        // peer veth - and with it the host end, since they die as a pair -
        // asynchronously via cleanup_net, off the critical stop path. A synchronous
        // delete here would block on a per-device RCU grace period for every
        // instance (O(N) rtnl_lock serialization on mass teardown) for no benefit,
        // as the namespace teardown already removes the interface.
    } else {
        LOG_DBG() << "Instance was never started, skipping itf cleanup" << Log::Field("instanceID", instanceID);
    }

    if (auto errDel = mNetns->DeleteNetworkNamespace(instanceID); !errDel.IsNone() && err.IsNone()) {
        err = AOS_ERROR_WRAP(errDel);
    }

    if (err.IsNone() && !hostIfName.IsEmpty()) {
        err = ClearInstanceHostIfName(instanceID);
    }

    return err;
}

Error NetworkManager::RemoveInstanceInterfaceConfig(const String& instanceID, const String& networkID,
    const String& hostIfName, DNSServerItf* dnsServer, bool hasBandwidth)
{
    Error err;

    if (dnsServer != nullptr) {
        if (auto errRemove = dnsServer->RemoveHost(instanceID); !errRemove.IsNone() && err.IsNone()) {
            err = AOS_ERROR_WRAP(errRemove);
        }
    } else {
        LOG_WRN() << "DNS server not found for cleanup" << Log::Field("instanceID", instanceID)
                  << Log::Field("networkID", networkID);
    }

    if (hasBandwidth) {
        if (auto errClear = mBandwidth->Clear(hostIfName); !errClear.IsNone() && err.IsNone()) {
            err = AOS_ERROR_WRAP(errClear);
        }
    }

    if (auto errRemove = mFirewall->RemoveInstance(instanceID); !errRemove.IsNone() && err.IsNone()) {
        err = AOS_ERROR_WRAP(errRemove);
    }

    return err;
}

Error NetworkManager::ClearInstanceHostIfName(const String& instanceID)
{
    auto info = MakeUnique<InstanceNetworkInfo>(mAllocator);
    if (!info) {
        LOG_ERR() << "Failed to allocate instance network info" << Log::Field("instanceID", instanceID)
                  << Log::Field(ErrorEnum::eNoMemory);

        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    bool needPersist = false;

    {
        LockGuard lock {mMutex};

        if (auto it = mInstanceNetworkInfos.Find(instanceID); it != mInstanceNetworkInfos.end()) {
            *info = it->mSecond;
            info->mHostIfName.Clear();
            needPersist = true;
        }
    }

    if (!needPersist) {
        return ErrorEnum::eNone;
    }

    if (auto errUpd = mStorage->UpdateInstanceNetworkInfo(*info); !errUpd.IsNone()) {
        LOG_ERR() << "Failed to clear host interface in storage" << Log::Field("instanceID", instanceID)
                  << Log::Field(errUpd);

        return AOS_ERROR_WRAP(errUpd);
    }

    LockGuard lock {mMutex};

    if (auto it = mInstanceNetworkInfos.Find(instanceID); it != mInstanceNetworkInfos.end()) {
        it->mSecond.mHostIfName.Clear();
    }

    return ErrorEnum::eNone;
}

Error NetworkManager::IsInstanceInNetwork(const String& instanceID, const String& networkID) const
{
    LockGuard lock {mMutex};

    LOG_DBG() << "Check if instance is in network" << Log::Field("instanceID", instanceID)
              << Log::Field("networkID", networkID);

    auto network = mRuntimeCache.Find(networkID);
    if (network == mRuntimeCache.end()) {
        return AOS_ERROR_WRAP(ErrorEnum::eNotFound);
    }

    LOG_DBG() << "Network data: " << static_cast<int32_t>(network->mSecond.Size());

    if (auto instance = network->mSecond.Find(instanceID); instance == network->mSecond.end()) {
        return AOS_ERROR_WRAP(ErrorEnum::eNotFound);
    }

    return ErrorEnum::eNone;
}

Error NetworkManager::UpdateInstanceNetworkCache(
    const String& instanceID, const String& networkID, const Array<StaticString<cHostNameLen>>& hosts)
{
    LockGuard lock {mMutex};

    LOG_DBG() << "Update instance network cache" << Log::Field("instanceID", instanceID)
              << Log::Field("networkID", networkID);

    auto network = mRuntimeCache.Find(networkID);
    if (network == mRuntimeCache.end()) {
        return AOS_ERROR_WRAP(ErrorEnum::eNotFound);
    }

    auto instance = network->mSecond.Find(instanceID);
    if (instance == network->mSecond.end()) {
        return AOS_ERROR_WRAP(ErrorEnum::eNotFound);
    }

    instance->mSecond = hosts;

    return ErrorEnum::eNone;
}

RetWithError<bool> NetworkManager::IsInstanceInterfaceAlive(
    const String& instanceID, const String& hostIfName, const String& bridgeIfName) const
{
    if (bridgeIfName.IsEmpty()) {
        return {false, ErrorEnum::eNone};
    }

    LinkInfo link;

    if (auto err = mNetIf->GetLink(hostIfName, link); !err.IsNone()) {
        if (err.Is(ErrorEnum::eNotFound)) {
            return {false, ErrorEnum::eNone};
        }

        return {false, AOS_ERROR_WRAP(err)};
    }

    if (link.mKind != LinkKindEnum::eVeth || link.mMaster != bridgeIfName) {
        return {false, ErrorEnum::eNone};
    }

    bool  nsExists = false;
    Error err;

    Tie(nsExists, err) = mNetns->IsNetworkNamespaceExist(instanceID);
    if (!err.IsNone()) {
        return {false, AOS_ERROR_WRAP(err)};
    }

    return {nsExists, ErrorEnum::eNone};
}

Error NetworkManager::InitInstance(const String& instanceID, const String& networkID)
{
    LOG_DBG() << "Adopt running instance" << Log::Field("instanceID", instanceID) << Log::Field("networkID", networkID);

    if (auto errCache = AddInstanceToCache(instanceID, networkID); !errCache.IsNone()) {
        return errCache;
    }

    Error err;

    auto cleanupCache = DeferRelease(&instanceID, [this, &networkID, &err](const String* id) {
        if (!err.IsNone()) {
            if (auto errRemove = RemoveInstanceFromCache(*id, networkID); !errRemove.IsNone()) {
                LOG_ERR() << "Failed to remove instance from cache" << Log::Field("instanceID", *id)
                          << Log::Field("networkID", networkID) << Log::Field(errRemove);
            }
        }
    });

    StaticString<cIPLen> instanceIP;

    auto config = MakeUnique<InstanceNetworkConfig>(mAllocator);
    if (!config) {
        err = AOS_ERROR_WRAP(ErrorEnum::eNoMemory);

        return err;
    }

    {
        LockGuard lock {mMutex};

        auto it = mInstanceNetworkInfos.Find(instanceID);
        if (it == mInstanceNetworkInfos.end()) {
            err = AOS_ERROR_WRAP(Error(ErrorEnum::eNotFound, "instance network info not found"));

            return err;
        }

        *config    = it->mSecond.mNetworkConfig;
        instanceIP = it->mSecond.mAllocatedParams.mIP;
    }

    auto hosts = MakeUnique<InstanceHosts>(mAllocator);
    if (!hosts) {
        err = AOS_ERROR_WRAP(ErrorEnum::eNoMemory);

        return err;
    }

    err = PrepareHosts(instanceID, networkID, *config, *hosts);
    if (!err.IsNone()) {
        return err;
    }

    err = mNetMonitor->StartInstanceMonitoring(instanceID, instanceIP, config->mDownloadLimit, config->mUploadLimit);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    auto cleanupMonitoring = DeferRelease(&instanceID, [this, &err](const String* id) {
        if (!err.IsNone()) {
            if (auto errStop = mNetMonitor->StopInstanceMonitoring(*id); !errStop.IsNone()) {
                LOG_ERR() << "Failed to stop instance monitoring on rollback" << Log::Field("instanceID", *id)
                          << Log::Field(errStop);
            }
        }
    });

    err = UpdateInstanceNetworkCache(instanceID, networkID, *hosts);
    if (!err.IsNone()) {
        return err;
    }

    return ErrorEnum::eNone;
}

Error NetworkManager::ReconcileInstances()
{
    LOG_DBG() << "Reconcile instances";

    struct Entry {
        StaticString<cIDLen>        mInstanceID;
        StaticString<cIDLen>        mNetworkID;
        StaticString<cInterfaceLen> mHostIfName;
        StaticString<cInterfaceLen> mBridgeIfName;
    };

    auto entries = MakeUnique<StaticArray<Entry, cMaxNumInstances>>(mAllocator);
    if (!entries) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    {
        LockGuard lock {mMutex};

        for (const auto& item : mInstanceNetworkInfos) {
            StaticString<cInterfaceLen> bridgeIfName;

            if (auto it = mNetworkProviders.Find(item.mSecond.mNetworkID); it != mNetworkProviders.end()) {
                bridgeIfName = it->mSecond.mBridgeIfName;
            }

            if (auto err
                = entries->PushBack({item.mFirst, item.mSecond.mNetworkID, item.mSecond.mHostIfName, bridgeIfName});
                !err.IsNone()) {
                return AOS_ERROR_WRAP(err);
            }
        }
    }

    for (const auto& entry : *entries) {
        if (entry.mHostIfName.IsEmpty()) {
            continue;
        }

        bool  alive = false;
        Error err;

        Tie(alive, err) = IsInstanceInterfaceAlive(entry.mInstanceID, entry.mHostIfName, entry.mBridgeIfName);
        if (!err.IsNone()) {
            LOG_WRN() << "Failed to check leftover instance interface" << Log::Field("instanceID", entry.mInstanceID)
                      << Log::Field("hostIfName", entry.mHostIfName) << Log::Field(err);
        }

        auto adopted = false;

        if (alive) {
            if (err = InitInstance(entry.mInstanceID, entry.mNetworkID); err.IsNone()) {
                adopted = true;
            } else {
                LOG_WRN() << "Failed to adopt leftover instance, falling back to cleanup"
                          << Log::Field("instanceID", entry.mInstanceID) << Log::Field(err);
            }
        }

        if (adopted) {
            if (auto dnsErr = EnsureDNSServer(entry.mNetworkID).mError; !dnsErr.IsNone()) {
                LOG_WRN() << "Failed to adopt DNS server for running instance"
                          << Log::Field("networkID", entry.mNetworkID) << Log::Field(dnsErr);
            }

            continue;
        }

        err = EnsureDNSServer(entry.mNetworkID).mError;
        if (!err.IsNone()) {
            LOG_WRN() << "Failed to adopt DNS server for leftover cleanup" << Log::Field("networkID", entry.mNetworkID)
                      << Log::Field(err);
        }

        err = DeleteInstanceNetworkConfig(entry.mInstanceID, entry.mNetworkID);
        if (!err.IsNone()) {
            LOG_WRN() << "Failed to delete leftover instance network config"
                      << Log::Field("instanceID", entry.mInstanceID) << Log::Field("networkID", entry.mNetworkID)
                      << Log::Field(err);
        }
    }

    return ErrorEnum::eNone;
}

Error NetworkManager::RefreshUplinkInterface()
{
    StaticString<cInterfaceLen> uplink;

    if (auto err = mNetIf->GetUplinkInterface(uplink); !err.IsNone()) {
        return AOS_ERROR_WRAP(Error(err, "no uplink interface to masquerade on"));
    }

    if (uplink.IsEmpty()) {
        return AOS_ERROR_WRAP(Error(ErrorEnum::eNotFound, "uplink interface name is empty"));
    }

    if (uplink != mUplinkIfName) {
        LOG_DBG() << "Uplink interface resolved" << Log::Field("uplink", uplink);
    }

    mUplinkIfName = uplink;

    return ErrorEnum::eNone;
}

// A default route that moves while SM is running is not tracked: that would
// need a netlink route subscription, which is out of scope here.
Error NetworkManager::ReassertMasquerades()
{
    auto networks = MakeUnique<StaticArray<NetworkInfo, cMaxNumOwners>>(mAllocator);
    if (!networks) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    {
        LockGuard lock {mMutex};

        for (const auto& [_, network] : mNetworkProviders) {
            if (auto err = networks->PushBack(network); !err.IsNone()) {
                return AOS_ERROR_WRAP(err);
            }
        }
    }

    for (const auto& network : *networks) {
        if (auto err = mFirewall->AddMasquerade(network.mSubnet, mUplinkIfName); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    }

    return ErrorEnum::eNone;
}

Error NetworkManager::RemoveFirewallOrphans()
{
    auto knownInstanceIDs = MakeUnique<StaticArray<StaticString<cIDLen>, cMaxNumInstances>>(mAllocator);
    if (!knownInstanceIDs) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    auto knownMasquerades = MakeUnique<StaticArray<MasqueradeParams, cMaxNumOwners>>(mAllocator);
    if (!knownMasquerades) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    {
        LockGuard lock {mMutex};

        for (const auto& [instanceID, _] : mInstanceNetworkInfos) {
            if (auto err = knownInstanceIDs->PushBack(instanceID); !err.IsNone()) {
                return AOS_ERROR_WRAP(err);
            }
        }

        for (const auto& [_, network] : mNetworkProviders) {
            if (auto err = knownMasquerades->PushBack({network.mSubnet, mUplinkIfName}); !err.IsNone()) {
                return AOS_ERROR_WRAP(err);
            }
        }
    }

    if (auto err = mFirewall->RemoveOrphans(*knownInstanceIDs, *knownMasquerades); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error NetworkManager::RemoveDNSOrphans()
{
    auto known = MakeUnique<StaticArray<StaticString<cIDLen>, cMaxNumOwners>>(mAllocator);
    if (!known) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    {
        LockGuard lock {mMutex};

        for (const auto& [_, info] : mInstanceNetworkInfos) {
            if (known->Contains(info.mNetworkID)) {
                continue;
            }

            if (auto err = known->PushBack(info.mNetworkID); !err.IsNone()) {
                return AOS_ERROR_WRAP(err);
            }
        }
    }

    if (auto err = mDNSName->RemoveOrphans(*known); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error NetworkManager::RestoreUnitNetworks()
{
    auto networkIDs = MakeUnique<StaticArray<StaticString<cIDLen>, cMaxNumOwners>>(mAllocator);
    if (!networkIDs) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    {
        LockGuard lock {mMutex};

        *networkIDs = mUnitNetworks;
    }

    for (const auto& networkID : *networkIDs) {
        LOG_DBG() << "Restore unit network" << Log::Field("networkID", networkID);

        if (auto err = EnsureNodeNetworkPhysical(networkID); !err.IsNone()) {
            LOG_ERR() << "Failed to restore unit network" << Log::Field("networkID", networkID) << Log::Field(err);
        }
    }

    return ErrorEnum::eNone;
}

Error NetworkManager::RemoveIdleDNSServers()
{
    auto idleNetworks = MakeUnique<StaticArray<StaticString<cIDLen>, cMaxNumOwners>>(mAllocator);
    if (!idleNetworks) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    LockGuard lock {mMutex};

    for (const auto& [networkID, _] : mDNSServers) {
        if (auto network = mRuntimeCache.Find(networkID);
            network != mRuntimeCache.end() && !network->mSecond.IsEmpty()) {
            continue;
        }

        if (auto err = idleNetworks->PushBack(networkID); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    }

    for (const auto& networkID : *idleNetworks) {
        if (auto err = RemoveDNSServer(networkID); !err.IsNone()) {
            LOG_WRN() << "Failed to remove idle DNS server" << Log::Field("networkID", networkID) << Log::Field(err);
        }
    }

    return ErrorEnum::eNone;
}

RetWithError<bool> NetworkManager::EnsureDNSServer(const String& networkID)
{
    NetworkInfo networkInfo;

    {
        LockGuard lock {mMutex};

        if (mDNSServers.Find(networkID) != mDNSServers.end()) {
            return {false, ErrorEnum::eNone};
        }

        auto it = mNetworkProviders.Find(networkID);
        if (it == mNetworkProviders.end()) {
            return {false, AOS_ERROR_WRAP(Error(ErrorEnum::eNotFound, "network provider not found"))};
        }

        networkInfo = it->mSecond;
    }

    LOG_DBG() << "Create DNS server" << Log::Field("networkID", networkID);

    DNSServerParams params;

    if (auto err = PrepareDNSServerParams(networkInfo, params); !err.IsNone()) {
        return {false, err};
    }

    DNSServerItf* handle = nullptr;
    Error         err;

    Tie(handle, err) = mDNSName->CreateServer(networkID, params);
    if (!err.IsNone()) {
        return {false, AOS_ERROR_WRAP(err)};
    }

    LockGuard lock {mMutex};

    if (auto setErr = mDNSServers.Set(networkID, handle); !setErr.IsNone()) {
        return {false, AOS_ERROR_WRAP(setErr)};
    }

    return {true, ErrorEnum::eNone};
}

void NetworkManager::RemoveUnusedDNSServer(const String& instanceID, const String& networkID)
{
    LockGuard lock {mMutex};

    // Another instance may have started on the network meanwhile and already uses the server.
    if (auto network = mRuntimeCache.Find(networkID); network != mRuntimeCache.end()
        && network->mSecond.ContainsIf([&instanceID](const auto& item) { return item.mFirst != instanceID; })) {
        return;
    }

    if (auto err = RemoveDNSServer(networkID); !err.IsNone()) {
        LOG_ERR() << "Failed to remove DNS server" << Log::Field("networkID", networkID) << Log::Field(err);
    }
}

Error NetworkManager::RemoveDNSServer(const String& networkID)
{
    if (mDNSServers.Find(networkID) == mDNSServers.end()) {
        return ErrorEnum::eNone;
    }

    LOG_DBG() << "Remove DNS server" << Log::Field("networkID", networkID);

    (void)mDNSServers.Remove(networkID);

    if (auto err = mDNSName->RemoveServer(networkID); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error NetworkManager::AddInstanceToCache(const String& instanceID, const String& networkID)
{
    LockGuard lock {mMutex};

    LOG_DBG() << "Add instance to cache" << Log::Field("instanceID", instanceID) << Log::Field("networkID", networkID);

    auto network = mRuntimeCache.Find(networkID);
    if (network == mRuntimeCache.end()) {
        if (auto err = mRuntimeCache.Emplace(networkID); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }

        network = mRuntimeCache.Find(networkID);
    }

    if (network->mSecond.Find(instanceID) != network->mSecond.end()) {
        return AOS_ERROR_WRAP(ErrorEnum::eAlreadyExist);
    }

    if (auto err = network->mSecond.Set(instanceID, InstanceHosts()); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error NetworkManager::RemoveInstanceFromCache(const String& instanceID, const String& networkID)
{
    LockGuard lock {mMutex};

    LOG_DBG() << "Remove instance from cache" << Log::Field("instanceID", instanceID)
              << Log::Field("networkID", networkID);

    auto network = mRuntimeCache.Find(networkID);
    if (network == mRuntimeCache.end()) {
        return AOS_ERROR_WRAP(ErrorEnum::eNotFound);
    }

    if (auto err = network->mSecond.Remove(instanceID); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (network->mSecond.IsEmpty()) {
        if (auto err = mRuntimeCache.Remove(networkID); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    }

    return ErrorEnum::eNone;
}

Error NetworkManager::ClearNetwork(const NetworkInfo& networkInfo)
{
    LOG_DBG() << "Clear network" << Log::Field("networkID", networkInfo.mNetworkID);

    Error err;

    if (auto errRemove = RemoveDNSServer(networkInfo.mNetworkID); !errRemove.IsNone() && err.IsNone()) {
        err = errRemove;
    }

    if (auto errMasq = mFirewall->RemoveMasquerade(networkInfo.mSubnet, mUplinkIfName);
        !errMasq.IsNone() && errMasq.Value() != ErrorEnum::eNotFound && err.IsNone()) {
        err = AOS_ERROR_WRAP(errMasq);
    }

    if (!networkInfo.mBridgeIfName.IsEmpty()) {
        if (auto errDel = mNetIf->DeleteLink(networkInfo.mBridgeIfName);
            !errDel.IsNone() && errDel.Value() != ErrorEnum::eNotFound && err.IsNone()) {
            err = AOS_ERROR_WRAP(errDel);
        }
    }

    if (!networkInfo.mVlanIfName.IsEmpty()) {
        if (auto errDel = mNetIf->DeleteLink(networkInfo.mVlanIfName);
            !errDel.IsNone() && errDel.Value() != ErrorEnum::eNotFound && err.IsNone()) {
            err = AOS_ERROR_WRAP(errDel);
        }
    }

    return err;
}

Error NetworkManager::PrepareHosts(const String& instanceID, const String& networkID,
    const InstanceNetworkConfig& network, Array<StaticString<cHostNameLen>>& hosts) const
{
    LockGuard lock {mMutex};

    LOG_DBG() << "Prepare hosts" << Log::Field("networkID", networkID);

    auto networkData = mRuntimeCache.Find(networkID);
    if (networkData == mRuntimeCache.end()) {
        return AOS_ERROR_WRAP(ErrorEnum::eNotFound);
    }

    if (auto instanceData = networkData->mSecond.Find(instanceID); instanceData == networkData->mSecond.end()) {
        return AOS_ERROR_WRAP(ErrorEnum::eNotFound);
    }

    for (const auto& host : network.mAliases) {
        if (auto err = PushHostWithDomain(host, networkID, hosts); !err.IsNone()) {
            return err;
        }
    }

    if (!network.mHostname.IsEmpty()) {
        if (auto err = PushHostWithDomain(network.mHostname, networkID, hosts); !err.IsNone()) {
            return err;
        }
    }

    if (!network.mInstanceIdent.mItemID.IsEmpty() && !network.mInstanceIdent.mSubjectID.IsEmpty()) {
        StaticString<cHostNameLen> host;

        (void)host.Format("%d.%s.%s", network.mInstanceIdent.mInstance, network.mInstanceIdent.mSubjectID.CStr(),
            network.mInstanceIdent.mItemID.CStr());

        if (auto err = PushHostWithDomain(host, networkID, hosts); !err.IsNone()) {
            return err;
        }

        if (network.mInstanceIdent.mInstance == 0) {
            (void)host.Format("%s.%s", network.mInstanceIdent.mSubjectID.CStr(), network.mInstanceIdent.mItemID.CStr());

            if (auto err = PushHostWithDomain(host, networkID, hosts); !err.IsNone()) {
                return err;
            }
        }
    }

    return IsHostnameExist(networkData->mSecond, hosts);
}

Error NetworkManager::PushHostWithDomain(
    const String& host, const String& networkID, Array<StaticString<cHostNameLen>>& hosts) const
{
    if (auto ret = hosts.Find(host); ret != hosts.end()) {
        return ErrorEnum::eAlreadyExist;
    }

    if (auto err = hosts.PushBack(host); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (host.Find('.') != host.end()) {
        StaticString<cHostNameLen> withDomain;

        if (auto err = withDomain.Format("%s.%s", host.CStr(), networkID.CStr()); !err.IsNone()) {
            return err;
        }

        if (hosts.Find(withDomain) != hosts.end()) {
            return ErrorEnum::eAlreadyExist;
        }

        return AOS_ERROR_WRAP(hosts.PushBack(withDomain));
    }

    return ErrorEnum::eNone;
}

Error NetworkManager::IsHostnameExist(
    const InstanceCache& instanceCache, const Array<StaticString<cHostNameLen>>& hosts) const
{
    for (const auto& host : hosts) {
        for (const auto& instance : instanceCache) {
            if (instance.mSecond.Find(host) != instance.mSecond.end()) {
                return ErrorEnum::eAlreadyExist;
            }
        }
    }

    return ErrorEnum::eNone;
}

Error NetworkManager::PrepareBridgeParams(
    const String& networkID, const aos::InstanceNetworkAllocation& networkParams, BridgeParams& params) const
{
    StaticString<cInterfaceLen> bridgeIfName;
    StaticString<cIPLen>        gateway;

    {
        LockGuard lock {mMutex};

        auto it = mNetworkProviders.Find(networkID);
        if (it == mNetworkProviders.end()) {
            return AOS_ERROR_WRAP(ErrorEnum::eNotFound);
        }

        bridgeIfName = it->mSecond.mBridgeIfName;
        gateway      = it->mSecond.mIP;
    }

    params.mBridgeIfName    = bridgeIfName;
    params.mContainerIfName = cDefaultContainerIfName;
    params.mGateway         = gateway;
    params.mHairpin         = true;

    if (auto slash = networkParams.mSubnet.Find('/'); slash != networkParams.mSubnet.end()) {
        if (auto err = params.mIPWithMask.Format("%s%s", networkParams.mIP.CStr(),
                networkParams.mSubnet.CStr() + (slash - networkParams.mSubnet.begin()));
            !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    } else {
        params.mIPWithMask = networkParams.mIP;
    }

    return ErrorEnum::eNone;
}

Error NetworkManager::PrepareInstanceFirewallParams(const InstanceNetworkConfig& networkConfig,
    const aos::InstanceNetworkAllocation& networkParams, InstanceFirewallParams& params) const
{
    params.mIP          = networkParams.mIP;
    params.mSubnet      = networkParams.mSubnet;
    params.mAllowPublic = true;

    StaticArray<StaticString<cPortLen>, cMaxExposedPort> portConfig;

    for (const auto& port : networkConfig.mExposedPorts) {
        if (auto err = port.Split(portConfig, '/'); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }

        if (portConfig.IsEmpty()) {
            return AOS_ERROR_WRAP(ErrorEnum::eInvalidArgument);
        }

        if (auto err = params.mInput.PushBack(
                {portConfig[0], portConfig.Size() > 1 ? portConfig[1] : String("tcp")}); // NOSONAR cpp:S5912
            !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    }

    for (const auto& rule : networkParams.mFirewallRules) {
        if (auto err = params.mOutput.PushBack({rule.mDstIP, rule.mDstPort, rule.mProto, rule.mSrcIP}); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    }

    return ErrorEnum::eNone;
}

Error NetworkManager::PrepareBandwidthParams(const InstanceNetworkConfig& networkConfig, BandwidthParams& params) const
{
    if (networkConfig.mIngressKbit > 0) {
        params.mIngressRate  = networkConfig.mIngressKbit * 1000;
        params.mIngressBurst = cBurstLen;
    }

    if (networkConfig.mEgressKbit > 0) {
        params.mEgressRate  = networkConfig.mEgressKbit * 1000;
        params.mEgressBurst = cBurstLen;
    }

    return ErrorEnum::eNone;
}

Error NetworkManager::PrepareDNSAliasesParams(const aos::InstanceNetworkAllocation& networkParams,
    const Array<StaticString<cHostNameLen>>& aliases, DNSAliasesParams& params) const
{
    params.mIP = networkParams.mIP;

    if (auto err = params.mAliases.Assign(aliases); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error NetworkManager::PrepareDNSServerParams(const NetworkInfo& network, DNSServerParams& params) const
{
    params.mBridgeIP     = network.mIP;
    params.mBridgeIfName = network.mBridgeIfName;

    return ErrorEnum::eNone;
}

RetWithError<bool> NetworkManager::IsLinkExist(const String& ifName) const
{
    LinkInfo link;

    if (auto err = mNetIf->GetLink(ifName, link); !err.IsNone()) {
        if (err.Is(ErrorEnum::eNotFound)) {
            return {false, ErrorEnum::eNone};
        }

        return {false, AOS_ERROR_WRAP(err)};
    }

    return {true, ErrorEnum::eNone};
}

Error NetworkManager::CreateNetwork(const NetworkInfo& network)
{
    LOG_DBG() << "Create network" << Log::Field("networkID", network.mNetworkID)
              << Log::Field("subnet", network.mSubnet) << Log::Field("ip", network.mIP)
              << Log::Field("vlanID", network.mVlanID) << Log::Field("bridgeIfName", network.mBridgeIfName)
              << Log::Field("vlanIfName", network.mVlanIfName);

    Error err;

    err = RefreshUplinkInterface();
    if (!err.IsNone()) {
        return err;
    }

    // A link may already be there when SM crashed without running its teardown.
    // Recreating it is not a no-op: the kernel takes RTM_NEWLINK without
    // NLM_F_EXCL as a modify request, so CreateVlan would push a freshly
    // generated MAC onto the live vlan and break the traffic of the instances
    // still running on it. Adopt what exists and create only what is missing.
    bool bridgeExists = false;

    Tie(bridgeExists, err) = IsLinkExist(network.mBridgeIfName);
    if (!err.IsNone()) {
        return err;
    }

    bool bridgeCreated = false;

    if (!bridgeExists) {
        err = mNetIfFactory->CreateBridge(network.mBridgeIfName, network.mIP, network.mSubnet);
        if (!err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }

        bridgeCreated = true;
    }

    auto cleanupBridge = DeferRelease(&network, [this, &err, bridgeCreated](const NetworkInfo* network) {
        if (!err.IsNone() && bridgeCreated) {
            if (auto deleteErr = mNetIf->DeleteLink(network->mBridgeIfName); !deleteErr.IsNone()) {
                LOG_ERR() << "Can't delete bridge interface" << Log::Field("ifName", network->mBridgeIfName)
                          << Log::Field(AOS_ERROR_WRAP(deleteErr));
            }
        }
    });

    bool vlanExists = false;

    Tie(vlanExists, err) = IsLinkExist(network.mVlanIfName);
    if (!err.IsNone()) {
        return err;
    }

    bool vlanCreated = false;

    if (!vlanExists) {
        // Create the vlan already enslaved to the bridge (master) in one operation,
        // avoiding a separate SetMasterLink round-trip.
        err = mNetIfFactory->CreateVlan(network.mVlanIfName, network.mVlanID, network.mBridgeIfName);
        if (!err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }

        vlanCreated = true;
    }

    auto cleanupVlan = DeferRelease(&network, [this, &err, vlanCreated](const NetworkInfo* network) {
        if (!err.IsNone() && vlanCreated) {
            if (auto deleteErr = mNetIf->DeleteLink(network->mVlanIfName); !deleteErr.IsNone()) {
                LOG_ERR() << "Can't delete vlan interface" << Log::Field("ifName", network->mVlanIfName)
                          << Log::Field(AOS_ERROR_WRAP(deleteErr));
            }
        }
    });

    // Masquerade is a per-network property (one rule per subnet), so it is
    // installed here on network creation rather than per instance.
    err = mFirewall->AddMasquerade(network.mSubnet, mUplinkIfName);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    LOG_DBG() << "Network created" << Log::Field("networkID", network.mNetworkID);

    return ErrorEnum::eNone;
}

Error NetworkManager::GenerateIfName(String& ifName, const String& ifPrefix)
{
    ifName.Clear();

    (void)ifName.Append(ifPrefix);

    auto randomString = String(ifName.Get() + ifPrefix.Size(), ifName.MaxSize() - ifPrefix.Size());

    if (auto err = crypto::GenerateRandomString<cMaxNetworkIDLen / 2>(randomString, *mRandom); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    (void)ifName.Resize(ifName.Size() + randomString.Size());

    return ErrorEnum::eNone;
}

void NetworkManager::DeferFirewallUpdate(const aos::networkmanager::PendingFirewallUpdate& update)
{
    LOG_DBG() << "Defer firewall update" << Log::Field("instanceIdent", update.mInstanceIdent)
              << Log::Field("rulesCount", update.mFirewallRules.Size());

    for (auto& deferred : mDeferredFirewallUpdates) {
        if (deferred.mInstanceIdent != update.mInstanceIdent) {
            continue;
        }

        deferred = update;

        return;
    }

    if (auto err = mDeferredFirewallUpdates.PushBack(update); !err.IsNone()) {
        LOG_ERR() << "Failed to defer firewall update" << Log::Field("instanceIdent", update.mInstanceIdent)
                  << Log::Field(err);
    }
}

void NetworkManager::TakeDeferredFirewallRules(const InstanceIdent& instanceIdent, InstanceNetworkAllocation* params)
{
    for (auto it = mDeferredFirewallUpdates.begin(); it != mDeferredFirewallUpdates.end(); ++it) {
        if (it->mInstanceIdent != instanceIdent) {
            continue;
        }

        if (params != nullptr) {
            MergeDeferredFirewallRules(*it, *params);
        }

        (void)mDeferredFirewallUpdates.Erase(it);

        return;
    }
}

void NetworkManager::MergeDeferredFirewallRules(
    const aos::networkmanager::PendingFirewallUpdate& deferred, InstanceNetworkAllocation& params)
{
    if (IsOutdatedFirewallUpdate(deferred, params.mIP)) {
        LOG_WRN() << "Dropping outdated deferred firewall update"
                  << Log::Field("instanceIdent", deferred.mInstanceIdent) << Log::Field("ip", params.mIP);

        return;
    }

    for (const auto& rule : deferred.mFirewallRules) {
        if (params.mFirewallRules.Contains(rule)) {
            continue;
        }

        if (auto err = params.mFirewallRules.PushBack(rule); !err.IsNone()) {
            LOG_ERR() << "Failed to apply deferred firewall rule"
                      << Log::Field("instanceIdent", deferred.mInstanceIdent) << Log::Field(err);
        }
    }
}

void NetworkManager::OnPendingFirewallUpdate(
    const String& nodeID, const aos::networkmanager::PendingFirewallUpdate& update)
{
    if (nodeID != mNodeID) {
        LOG_WRN() << "Ignoring pending firewall update for different node" << Log::Field("expectedNodeID", mNodeID)
                  << Log::Field("receivedNodeID", nodeID);

        return;
    }

    LOG_DBG() << "Received pending firewall update" << Log::Field("instanceIdent", update.mInstanceIdent)
              << Log::Field("rulesCount", update.mFirewallRules.Size());

    auto info = MakeUnique<InstanceNetworkInfo>(mAllocator);
    if (!info) {
        LOG_ERR() << "Failed to allocate instance network info" << Log::Field(ErrorEnum::eNoMemory);

        return;
    }

    {
        LockGuard lock {mMutex};

        if (!SetPendingFirewallRules(update, *info)) {
            return;
        }
    }

    ApplyPendingFirewallRules(*info);
}

bool NetworkManager::SetPendingFirewallRules(
    const aos::networkmanager::PendingFirewallUpdate& update, InstanceNetworkInfo& info)
{
    auto it = mInstanceNetworkInfos.FindIf(
        [&update](const auto& item) { return item.mSecond.mNetworkConfig.mInstanceIdent == update.mInstanceIdent; });
    if (it == mInstanceNetworkInfos.end()) {
        DeferFirewallUpdate(update);

        return false;
    }

    const auto& instanceID = it->mFirst;
    const auto  isRunning  = IsInstanceRunning(instanceID, it->mSecond.mNetworkID);

    if (IsOutdatedFirewallUpdate(update, it->mSecond.mAllocatedParams.mIP)) {
        LOG_WRN() << "Ignoring outdated firewall update" << Log::Field("instanceID", instanceID)
                  << Log::Field("ip", it->mSecond.mAllocatedParams.mIP);

        return false;
    }

    const auto unchanged = IsSameFirewallRules(it->mSecond.mAllocatedParams.mFirewallRules, update.mFirewallRules);

    if (unchanged && !mUnappliedFirewalls.Contains(instanceID)) {
        LOG_DBG() << "Firewall rules unchanged" << Log::Field("instanceID", instanceID);

        return false;
    }

    if (!isRunning) {
        SetFirewallApplied(instanceID, false);
    }

    if (!unchanged) {
        if (auto err = StoreFirewallRules(it->mSecond, update.mFirewallRules); !err.IsNone()) {
            LOG_ERR() << "Failed to update instance network info" << Log::Field("instanceID", instanceID)
                      << Log::Field(err);

            return false;
        }
    }

    info = it->mSecond;

    return isRunning;
}

Error NetworkManager::StoreFirewallRules(InstanceNetworkInfo& cachedInfo, const Array<FirewallRule>& rules)
{
    auto info = MakeUnique<InstanceNetworkInfo>(mAllocator, cachedInfo);
    if (!info) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    info->mAllocatedParams.mFirewallRules = rules;

    if (auto err = mStorage->UpdateInstanceNetworkInfo(*info); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    cachedInfo.mAllocatedParams.mFirewallRules = rules;

    return ErrorEnum::eNone;
}

void NetworkManager::ApplyPendingFirewallRules(const InstanceNetworkInfo& info)
{
    auto err = UpdateInstanceFirewall(info.mInstanceID, info.mNetworkID, info.mNetworkConfig, info.mAllocatedParams);
    if (!err.IsNone()) {
        LOG_ERR() << "Failed to update instance firewall" << Log::Field("instanceID", info.mInstanceID)
                  << Log::Field(err);
    }

    LockGuard lock {mMutex};

    SetFirewallApplied(info.mInstanceID, err.IsNone());
}

bool NetworkManager::IsInstanceRunning(const String& instanceID, const String& networkID) const
{
    auto network = mRuntimeCache.Find(networkID);

    return network != mRuntimeCache.end() && network->mSecond.Find(instanceID) != network->mSecond.end();
}

bool NetworkManager::IsSameFirewallRules(const Array<FirewallRule>& current, const Array<FirewallRule>& rules)
{
    if (current.Size() != rules.Size()) {
        return false;
    }

    return !rules.ContainsIf([&current](const FirewallRule& rule) { return !current.Contains(rule); });
}

bool NetworkManager::IsOutdatedFirewallUpdate(
    const aos::networkmanager::PendingFirewallUpdate& update, const String& ip)
{
    return update.mFirewallRules.ContainsIf([&ip](const FirewallRule& rule) { return rule.mSrcIP != ip; });
}

void NetworkManager::SetFirewallApplied(const String& instanceID, bool applied)
{
    if (applied) {
        (void)mUnappliedFirewalls.Remove(instanceID);

        return;
    }

    if (mUnappliedFirewalls.Contains(instanceID)) {
        return;
    }

    if (auto err = mUnappliedFirewalls.PushBack(instanceID); !err.IsNone()) {
        LOG_ERR() << "Failed to track unapplied firewall" << Log::Field("instanceID", instanceID) << Log::Field(err);
    }
}

void NetworkManager::OnUnitNetworksUpdate(const String& nodeID, const Array<StaticString<cIDLen>>& networkIDs)
{
    if (nodeID != mNodeID) {
        LOG_WRN() << "Ignoring unit networks update for different node" << Log::Field("expectedNodeID", mNodeID)
                  << Log::Field("receivedNodeID", nodeID);

        return;
    }

    LOG_DBG() << "Received unit networks update" << Log::Field("count", networkIDs.Size());

    auto droppedNetworks = MakeUnique<StaticArray<StaticString<cIDLen>, cMaxNumOwners>>(mAllocator);
    if (!droppedNetworks) {
        LOG_ERR() << "Failed to allocate dropped networks" << Log::Field(ErrorEnum::eNoMemory);

        return;
    }

    {
        LockGuard lock {mMutex};

        if (auto err = mUnitNetworks.Assign(networkIDs); !err.IsNone()) {
            LOG_ERR() << "Failed to set unit networks" << Log::Field(AOS_ERROR_WRAP(err));

            return;
        }

        for (const auto& [networkID, _] : mNetworkProviders) {
            if (mUnitNetworks.Contains(networkID)) {
                continue;
            }

            if (auto err = droppedNetworks->PushBack(networkID); !err.IsNone()) {
                LOG_ERR() << "Failed to add dropped network" << Log::Field("networkID", networkID)
                          << Log::Field(AOS_ERROR_WRAP(err));
            }
        }
    }

    for (const auto& networkID : *droppedNetworks) {
        RemoveNodeNetworkIfUnused(networkID);
    }

    for (const auto& networkID : networkIDs) {
        if (auto err = EnsureNodeNetwork(networkID); !err.IsNone()) {
            LOG_ERR() << "Failed to ensure unit network" << Log::Field("networkID", networkID) << Log::Field(err);

            continue;
        }

        if (auto err = EnsureNodeNetworkPhysical(networkID); !err.IsNone()) {
            LOG_ERR() << "Failed to create unit network" << Log::Field("networkID", networkID) << Log::Field(err);
        }
    }
}

void NetworkManager::OnConnect()
{
    LOG_DBG() << "SM connected to CM, synchronizing network state";

    auto instances = MakeUnique<StaticArray<InstanceNetworkStateInfo, cMaxNumInstances>>(mAllocator);
    if (!instances) {
        LOG_ERR() << "Failed to allocate instances sync state" << Log::Field(ErrorEnum::eNoMemory);

        return;
    }

    {
        LockGuard lock {mMutex};

        for (const auto& [id, info] : mInstanceNetworkInfos) {
            // Only sync running instances (present in runtime cache)
            if (auto network = mRuntimeCache.Find(info.mNetworkID);
                network == mRuntimeCache.end() || network->mSecond.Find(id) == network->mSecond.end()) {
                continue;
            }

            if (auto err = instances->EmplaceBack(info.mNetworkConfig.mInstanceIdent, info.mNetworkID,
                    info.mAllocatedParams.mIP, info.mAllocatedParams.mFirewallRules);
                !err.IsNone()) {
                LOG_ERR() << "Failed to add instance to sync state" << Log::Field(err);

                return;
            }
        }
    }

    if (auto err = mNetworkProvider->SyncNetworkState(mNodeID, *instances); !err.IsNone()) {
        LOG_ERR() << "Failed to sync network state with CM" << Log::Field(err);
    }
}

Error NetworkManager::UpdateInstanceFirewall(const String& instanceID, const String& networkID,
    const InstanceNetworkConfig& networkConfig, const aos::InstanceNetworkAllocation& networkParams)
{
    LOG_DBG() << "Updating instance firewall" << Log::Field("instanceID", instanceID)
              << Log::Field("networkID", networkID);

    auto firewallParams = MakeUnique<InstanceFirewallParams>(mAllocator);
    if (!firewallParams) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    if (auto err = PrepareInstanceFirewallParams(networkConfig, networkParams, *firewallParams); !err.IsNone()) {
        return err;
    }

    if (auto err = mFirewall->UpdateInstance(instanceID, *firewallParams); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

} // namespace aos::sm::networkmanager
