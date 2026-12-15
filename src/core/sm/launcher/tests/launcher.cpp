/*
 * Copyright (C) 2025 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <future>
#include <list>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <tuple>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <core/common/monitoring/monitoring.hpp>
#include <core/common/tests/mocks/cloudconnectionmock.hpp>
#include <core/common/tests/mocks/instancestatusprovidermock.hpp>
#include <core/common/tests/mocks/iteminfoprovidermock.hpp>
#include <core/common/tests/mocks/itemstatusprovidermock.hpp>
#include <core/common/tests/mocks/ocispecmock.hpp>
#include <core/common/tests/stubs/testallocator.hpp>
#include <core/common/tests/utils/log.hpp>
#include <core/common/tests/utils/utils.hpp>
#include <core/common/tools/heapallocator.hpp>
#include <core/sm/launcher/itf/rebooter.hpp>
#include <core/sm/launcher/itf/updatechecker.hpp>
#include <core/sm/launcher/launcher.hpp>
#include <core/sm/tests/mocks/instanceidprovidermock.hpp>
#include <core/sm/tests/mocks/networkmanagermock.hpp>
#include <core/sm/tests/mocks/resourcemanagermock.hpp>

#include "mocks/imagemanagermock.hpp"
#include "mocks/runtimemock.hpp"
#include "stubs/statushandlerstub.hpp"
#include "stubs/storagestub.hpp"

using namespace testing;

namespace aos {
/***********************************************************************************************************************
 * Operators
 **********************************************************************************************************************/

std::ostream& operator<<(std::ostream& os, const InstanceIdent& ident)
{
    return os << "{" << ident.mItemID.CStr() << ":" << ident.mSubjectID.CStr() << ":" << ident.mInstance << "}";
}

std::ostream& operator<<(std::ostream& os, const InstanceStatus& status)
{
    return os << "{" << static_cast<const InstanceIdent&>(status) << ":" << status.mVersion.CStr() << ":"
              << status.mRuntimeID.CStr() << ":" << status.mState.ToString().CStr() << ":"
              << tests::utils::ErrorToStr(status.mError) << "}";
}

namespace sm::launcher {
std::ostream& operator<<(std::ostream& os, const InstanceStatus& status)
{
    return os << "{" << static_cast<const InstanceIdent&>(status) << ":" << status.mRuntimeID.CStr() << ":"
              << status.mState.ToString().CStr() << ":" << tests::utils::ErrorToStr(status.mError) << "}";
}

} // namespace sm::launcher

} // namespace aos

namespace aos::sm::launcher {
namespace {

using aos::tests::TestAllocator;

/***********************************************************************************************************************
 * Static
 **********************************************************************************************************************/

InstanceInfo CreateInstanceInfo(const String& itemID, uint64_t instance, const String& version, const String& runtimeID,
    const UpdateItemType& type = UpdateItemTypeEnum::eService)
{
    InstanceInfo info;

    info.mItemID    = itemID;
    info.mSubjectID = "";
    info.mInstance  = instance;
    info.mVersion   = version;
    info.mRuntimeID = runtimeID;
    info.mType      = type;

    return info;
}

RuntimeInfo CreateRuntimeInfo(const String& runtimeID)
{
    RuntimeInfo info;

    info.mRuntimeID = runtimeID;

    return info;
}

void SetInstanceStatus(const InstanceIdent& instance, InstanceStateEnum state, InstanceStatus& status)
{
    static_cast<InstanceIdent&>(status) = instance;
    status.mState                       = state;
}

void SetInstanceStatus(const InstanceInfo& instance, InstanceStateEnum state, InstanceStatus& status)
{
    SetInstanceStatus(static_cast<const InstanceIdent&>(instance), state, status);
    status.mRuntimeID = instance.mRuntimeID;
}

InstanceStatus CreateInstanceStatus(
    const InstanceIdent& instance, const String& version, const String& runtimeID, InstanceStateEnum state)
{
    InstanceStatus status;

    SetInstanceStatus(instance, state, status);
    status.mVersion   = version;
    status.mRuntimeID = runtimeID;

    return status;
}

InstanceStatus CreateInstanceStatus(const InstanceInfo& instance, InstanceStateEnum state,
    const UpdateItemTypeEnum type = UpdateItemTypeEnum::eService, bool persistent = false)
{
    InstanceStatus status = CreateInstanceStatus(
        static_cast<const InstanceIdent&>(instance), instance.mVersion, instance.mRuntimeID, state);

    status.mType       = type;
    status.mPersistent = persistent;

    return status;
}

monitoring::InstanceMonitoringData CreateMonitoringData(const InstanceInfo& instance)
{
    monitoring::InstanceMonitoringData data;

    data.mInstanceIdent = static_cast<const InstanceIdent&>(instance);
    data.mRuntimeID     = instance.mRuntimeID;

    return data;
}

auto ItemsInstalled(std::vector<std::string> itemIDs)
{
    return [itemIDs = std::move(itemIDs)](Array<UpdateItemStatus>& statuses) {
        for (const auto& itemID : itemIDs) {
            UpdateItemStatus installed;

            installed.mItemID  = itemID.c_str();
            installed.mVersion = "1.0.0";
            installed.mState   = ItemStateEnum::eInstalled;

            if (auto err = statuses.PushBack(installed); !err.IsNone()) {
                return err;
            }
        }

        return Error(ErrorEnum::eNone);
    };
}

// The manifest digest carries the item ID to provide the item configs of different items.
InstanceInfo CreateDependentInfo(const char* itemID)
{
    auto info = CreateInstanceInfo(itemID, 0, "1.0.0", "runtime0");

    info.mManifestDigest = itemID;

    return info;
}

oci::RuntimeDependency CreateDependency(const char* itemID, const char* versions = "",
    oci::DependencyConditionEnum condition = oci::DependencyConditionEnum::eStarted)
{
    oci::RuntimeDependency dep;

    dep.mItemID    = itemID;
    dep.mVersions  = versions;
    dep.mCondition = condition;

    return dep;
}

} // namespace

/***********************************************************************************************************************
 * Suite
 **********************************************************************************************************************/

class LauncherTest : public Test {
protected:
    static constexpr auto cWaitTimeout = Time::cSeconds;

    static void SetUpTestSuite()
    {
        tests::utils::InitLog();

        LOG_INF() << "Launcher size" << Log::Field("size", sizeof(Launcher));
    }

    void SetUp() override
    {
        EXPECT_CALL(mRuntime0, Start).WillRepeatedly(Return(ErrorEnum::eNone));
        EXPECT_CALL(mRuntime0, Stop).WillRepeatedly(Return(ErrorEnum::eNone));
        EXPECT_CALL(mRuntime0, GetRuntimeInfo)
            .WillRepeatedly(DoAll(SetArgReferee<0>(CreateRuntimeInfo("runtime0")), Return(ErrorEnum::eNone)));
        EXPECT_CALL(mRuntime0, InitInstances).WillRepeatedly(Return(ErrorEnum::eNone));

        EXPECT_CALL(mRuntime1, Start).WillRepeatedly(Return(ErrorEnum::eNone));
        EXPECT_CALL(mRuntime1, Stop).WillRepeatedly(Return(ErrorEnum::eNone));
        EXPECT_CALL(mRuntime1, GetRuntimeInfo)
            .WillRepeatedly(DoAll(SetArgReferee<0>(CreateRuntimeInfo("runtime1")), Return(ErrorEnum::eNone)));
        EXPECT_CALL(mRuntime1, InitInstances).WillRepeatedly(Return(ErrorEnum::eNone));

        mImageManifest.mItemConfig.EmplaceValue();

        EXPECT_CALL(mItemInfoProvider, GetBlobPath).WillRepeatedly(Return(ErrorEnum::eNone));
        EXPECT_CALL(mOCISpec, LoadImageManifest)
            .WillRepeatedly(DoAll(SetArgReferee<1>(mImageManifest), Return(ErrorEnum::eNone)));
        EXPECT_CALL(mOCISpec, LoadImageConfig)
            .WillRepeatedly(DoAll(SetArgReferee<1>(mImageConfig), Return(ErrorEnum::eNone)));
        EXPECT_CALL(mOCISpec, LoadItemConfig)
            .WillRepeatedly(DoAll(SetArgReferee<1>(mItemConfig), Return(ErrorEnum::eNone)));

        EXPECT_CALL(mCloudConnection, SubscribeListener)
            .WillRepeatedly(Invoke([&](cloudconnection::ConnectionListenerItf& listener) {
                mCloudConnectionListener = &listener;

                return ErrorEnum::eNone;
            }));
        EXPECT_CALL(mCloudConnection, UnsubscribeListener).WillRepeatedly(Return(ErrorEnum::eNone));
        EXPECT_CALL(mCloudConnection, IsConnected).WillRepeatedly(Return(true));

        EXPECT_CALL(mInstanceIDProvider, GetInstanceID).WillRepeatedly(Return(ErrorEnum::eNone));
        EXPECT_CALL(mNetworkManager, CreateInstanceNetwork).WillRepeatedly(Return(ErrorEnum::eNone));
        EXPECT_CALL(mNetworkManager, StartInstanceNetwork).WillRepeatedly(Return(ErrorEnum::eNone));
        EXPECT_CALL(mNetworkManager, StopInstanceNetwork).WillRepeatedly(Return(ErrorEnum::eNone));
        EXPECT_CALL(mNetworkManager, ReleaseInstanceNetwork).WillRepeatedly(Return(ErrorEnum::eNone));
        EXPECT_CALL(mNetworkManager, BeginBatch()).WillRepeatedly(Return(ErrorEnum::eNone));
        EXPECT_CALL(mNetworkManager, FlushBatch(_)).WillRepeatedly(Return(ErrorEnum::eNone));
    }

    Error InitLauncher()
    {
        return mLauncher.Init(mAllocator, GetRuntimesArray(), mImageManager, mItemStatusProvider, mStatusHandler,
            mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection, mNetworkManager,
            mInstanceIDProvider, mResourceInfoProvider);
    }

    void StartLauncher()
    {
        auto err = InitLauncher();
        ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

        err = mLauncher.Start();
        ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

        err = mLauncher.GetInstancesStatuses(mReceivedStatuses);
        ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
    }

    void ExpectItemDependencies(
        const std::map<std::string, std::vector<oci::RuntimeDependency>>& deps, std::vector<std::string> itemIDs)
    {
        // The blob paths carry the item ID to provide the item configs of different items.
        EXPECT_CALL(mItemInfoProvider, GetBlobPath).WillRepeatedly(Invoke([](const String& digest, String& path) {
            return path.Assign(digest);
        }));
        EXPECT_CALL(mOCISpec, LoadImageManifest)
            .WillRepeatedly(Invoke([this](const String& path, oci::ImageManifest& manifest) {
                manifest = mImageManifest;

                manifest.mItemConfig->mDigest = path;

                return ErrorEnum::eNone;
            }));
        EXPECT_CALL(mOCISpec, LoadItemConfig)
            .WillRepeatedly(Invoke([this, deps](const String& path, oci::ItemConfig& itemConfig) {
                itemConfig = mItemConfig;

                if (auto it = deps.find(path.CStr()); it != deps.end()) {
                    for (const auto& dep : it->second) {
                        itemConfig.mRuntimesDeps.PushBack(dep);
                    }
                }

                return ErrorEnum::eNone;
            }));
        EXPECT_CALL(mItemStatusProvider, GetItemsStatuses).WillRepeatedly(Invoke(ItemsInstalled(std::move(itemIDs))));
    }

    bool WaitInstanceState(const InstanceIdent& instance, InstanceState state)
    {
        for (auto start = std::chrono::steady_clock::now();
             std::chrono::steady_clock::now() - start < std::chrono::seconds(5);
             std::this_thread::sleep_for(std::chrono::milliseconds(10))) {
            auto statuses = std::make_unique<InstanceStatusArray>();

            if (!mLauncher.GetInstancesStatuses(*statuses).IsNone()) {
                continue;
            }

            if (auto status = FindStatus(instance, *statuses); status && status->mState == state) {
                return true;
            }
        }

        return false;
    }

    void ExpectStartStopInstances()
    {
        for (auto* runtime : {&mRuntime0, &mRuntime1}) {
            EXPECT_CALL(*runtime, StartInstance)
                .WillRepeatedly(Invoke([](const InstanceInfo& instance, InstanceStatus& status) {
                    SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

                    return ErrorEnum::eNone;
                }));
            EXPECT_CALL(*runtime, StopInstance).WillRepeatedly(Return(ErrorEnum::eNone));
        }
    }

    void ExpectInstanceIDs()
    {
        EXPECT_CALL(mInstanceIDProvider, GetInstanceID)
            .WillRepeatedly(Invoke([](const InstanceIdent& instance, String& instanceID) {
                return GetTestInstanceID(instance, instanceID);
            }));
    }

    static Error GetTestInstanceID(const InstanceIdent& instance, String& instanceID)
    {
        const auto id = std::string(instance.mItemID.CStr()) + "_" + std::to_string(instance.mInstance);

        return instanceID.Assign(String(id.c_str()));
    }

    // Runs the desired set built the way CM builds it: the start instances replace or add instances and the stop
    // instances are removed from the set. The initial set is the instances stored by the launcher.
    Error UpdateInstances(const Array<InstanceIdent>& stopInstances, const Array<InstanceInfo>& startInstances)
    {
        if (!mRunInstancesInitialized) {
            auto storedInstances = std::make_unique<InstanceInfoArray>();

            if (auto err = mStorage.GetAllInstancesInfos(*storedInstances); !err.IsNone()) {
                return err;
            }

            mRunInstances.assign(storedInstances->begin(), storedInstances->end());
            mRunInstancesInitialized = true;
        }

        for (const auto& stopInstance : stopInstances) {
            mRunInstances.erase(std::remove_if(mRunInstances.begin(), mRunInstances.end(),
                                    [&stopInstance](const InstanceInfo& info) {
                                        return static_cast<const InstanceIdent&>(info) == stopInstance;
                                    }),
                mRunInstances.end());
        }

        for (const auto& startInstance : startInstances) {
            auto it = std::find_if(
                mRunInstances.begin(), mRunInstances.end(), [&startInstance](const InstanceInfo& info) {
                    return static_cast<const InstanceIdent&>(info) == static_cast<const InstanceIdent&>(startInstance);
                });

            if (it != mRunInstances.end()) {
                *it = startInstance;
            } else {
                mRunInstances.push_back(startInstance);
            }
        }

        auto instances = std::make_unique<InstanceInfoArray>();

        for (const auto& instance : mRunInstances) {
            if (auto err = instances->PushBack(instance); !err.IsNone()) {
                return err;
            }
        }

        // Skip the node instances statuses set before the request, e.g. on module start.
        mStatusHandler.ClearStatuses();

        return mLauncher.RunInstances(*instances, mRunStatuses);
    }

    // Replaces the desired set by the given instances: the other instances are stopped.
    Error RunOnly(const std::vector<InstanceInfo>& instances)
    {
        mRunInstances.clear();
        mRunInstancesInitialized = true;

        return RunUpdate({}, instances);
    }

    Error RunUpdate(const std::vector<InstanceIdent>& stopInstances, const std::vector<InstanceInfo>& startInstances)
    {
        const auto stop  = stopInstances.empty() ? Array<InstanceIdent>()
                                                 : Array<InstanceIdent>(stopInstances.data(), stopInstances.size());
        const auto start = startInstances.empty() ? Array<InstanceInfo>()
                                                  : Array<InstanceInfo>(startInstances.data(), startInstances.size());

        if (auto err = UpdateInstances(stop, start); !err.IsNone()) {
            return err;
        }

        if (auto err = mStatusHandler.WaitStatuses(mReceivedStatuses, cWaitTimeout); !err.IsNone()) {
            return err;
        }

        return mLauncher.GetInstancesStatuses(mReceivedStatuses);
    }

    const InstanceStatus* FindStatus(const InstanceIdent& instance) const
    {
        return FindStatus(instance, mReceivedStatuses);
    }

    static const InstanceStatus* FindStatus(const InstanceIdent& instance, const Array<InstanceStatus>& statuses)
    {
        auto it = statuses.FindIf([&instance](const InstanceStatus& status) {
            return static_cast<const InstanceIdent&>(status) == instance;
        });

        return it != statuses.end() ? &(*it) : nullptr;
    }

    StaticArray<RuntimeItf*, cMaxNumNodeRuntimes> GetRuntimesArray()
    {
        StaticArray<RuntimeItf*, cMaxNumNodeRuntimes> runtimes;

        runtimes.PushBack(&mRuntime0);
        runtimes.PushBack(&mRuntime1);

        return runtimes;
    }

    // mAllocator must be declared (and therefore destroyed) after any member that allocates from it, since
    // members are destroyed in reverse declaration order.
    TestAllocator mAllocator;

    Launcher mLauncher;

    StrictMock<RuntimeMock>                                mRuntime0;
    StrictMock<RuntimeMock>                                mRuntime1;
    NiceMock<imagemanager::ImageManagerMock>               mImageManager;
    NiceMock<common::imagemanager::ItemStatusProviderMock> mItemStatusProvider;
    StorageStub                                            mStorage;
    StatusHandlerStub                                      mStatusHandler;
    StrictMock<oci::OCISpecMock>                           mOCISpec;
    StrictMock<common::imagemanager::ItemInfoProviderMock> mItemInfoProvider;
    StrictMock<cloudconnection::CloudConnectionMock>       mCloudConnection;
    StrictMock<networkmanager::NetworkManagerMock>         mNetworkManager;
    instancestatusprovider::ListenerMock                   mStatusListener;
    InstanceStatusArray                                    mReceivedStatuses;
    InstanceStatusArray                                    mRunStatuses;
    std::vector<InstanceInfo>                              mRunInstances;
    bool                                                   mRunInstancesInitialized {};
    cloudconnection::ConnectionListenerItf*                mCloudConnectionListener {};
    StrictMock<InstanceIDProviderMock>                     mInstanceIDProvider;
    StrictMock<resourcemanager::ResourceInfoProviderMock>  mResourceInfoProvider;

    oci::ImageManifest mImageManifest;
    oci::ImageConfig   mImageConfig;
    oci::ItemConfig    mItemConfig;
};

/***********************************************************************************************************************
 * Tests
 **********************************************************************************************************************/

TEST_F(LauncherTest, NoStoredInstancesOnModuleStart)
{
    auto err = mLauncher.Init(mAllocator, GetRuntimesArray(), mImageManager, mItemStatusProvider, mStatusHandler,
        mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection, mNetworkManager, mInstanceIDProvider,
        mResourceInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.GetInstancesStatuses(mReceivedStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, InitInstances)
{
    const std::vector cStoredInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
        CreateInstanceInfo("item1", 1, "1.0.0", "runtime1"),
        CreateInstanceInfo("item2", 2, "1.0.0", "runtime0"),
    };

    const std::vector cRuntime0Infos = {cStoredInfos[0], cStoredInfos[2]};
    const std::vector cRuntime1Infos = {cStoredInfos[1]};

    mStorage.Init(cStoredInfos);

    auto err = mLauncher.Init(mAllocator, GetRuntimesArray(), mImageManager, mItemStatusProvider, mStatusHandler,
        mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection, mNetworkManager, mInstanceIDProvider,
        mResourceInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_CALL(mRuntime0, InitInstances(Array<InstanceInfo>(&cRuntime0Infos.front(), cRuntime0Infos.size())))
        .WillOnce(Return(ErrorEnum::eNone));
    EXPECT_CALL(mRuntime1, InitInstances(Array<InstanceInfo>(&cRuntime1Infos.front(), cRuntime1Infos.size())))
        .WillOnce(Return(ErrorEnum::eNone));

    EXPECT_CALL(mRuntime0, StartInstance)
        .WillRepeatedly(Invoke([](const InstanceInfo& instance, InstanceStatus& status) {
            SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

            return ErrorEnum::eNone;
        }));

    EXPECT_CALL(mRuntime1, StartInstance)
        .WillRepeatedly(Invoke([](const InstanceInfo& instance, InstanceStatus& status) {
            SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

            return ErrorEnum::eNone;
        }));

    err = mLauncher.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_CALL(mRuntime0, StopInstance)
        .WillRepeatedly(Invoke([](const InstanceIdent& instance, InstanceStatus& status) {
            SetInstanceStatus(instance, InstanceStateEnum::eInactive, status);

            return ErrorEnum::eNone;
        }));

    EXPECT_CALL(mRuntime1, StopInstance)
        .WillRepeatedly(Invoke([](const InstanceIdent& instance, InstanceStatus& status) {
            SetInstanceStatus(instance, InstanceStateEnum::eInactive, status);

            return ErrorEnum::eNone;
        }));

    err = mLauncher.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, SendActiveComponentNodeInstancesStatusOnModuleStart)
{
    const std::vector cRuntime0Components = {
        CreateInstanceStatus(CreateInstanceInfo("item0", 0, "1.0.1", "runtime0"), InstanceStateEnum::eActive,
            UpdateItemTypeEnum::eComponent),
        CreateInstanceStatus(CreateInstanceInfo("item1", 0, "1.0.0", "runtime0"), InstanceStateEnum::eInactive,
            UpdateItemTypeEnum::eComponent, true),
        CreateInstanceStatus(CreateInstanceInfo("item2", 2, "1.0.0", "runtime0"), InstanceStateEnum::eActive,
            UpdateItemTypeEnum::eService),
    };

    const std::vector cStoredInfos = {
        CreateInstanceInfo("item0", 0, "1.0.1", "runtime0", UpdateItemTypeEnum::eComponent),
    };

    mStorage.Init(cStoredInfos);

    const auto cActiveComponent = static_cast<const InstanceIdent&>(cRuntime0Components[0]);

    EXPECT_CALL(mRuntime0, Start).WillOnce(Invoke([&]() {
        mLauncher.OnInstancesStatusesReceived(
            Array<InstanceStatus>(cRuntime0Components.data(), cRuntime0Components.size()));

        return ErrorEnum::eNone;
    }));

    EXPECT_CALL(mRuntime0, StartInstance).WillOnce(Invoke([&](const InstanceInfo& info, InstanceStatus& status) {
        EXPECT_EQ(static_cast<const InstanceIdent&>(info), cActiveComponent);

        status = cRuntime0Components[0];

        return ErrorEnum::eNone;
    }));

    auto err = mLauncher.Init(mAllocator, GetRuntimesArray(), mImageManager, mItemStatusProvider, mStatusHandler,
        mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection, mNetworkManager, mInstanceIDProvider,
        mResourceInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.GetInstancesStatuses(mReceivedStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), 1);
    EXPECT_EQ(mReceivedStatuses[0], cRuntime0Components[0]);

    EXPECT_CALL(mRuntime0, StopInstance(cActiveComponent, _)).Times(0);

    err = mLauncher.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, DoNotSendUpdateInstancesStatusesBeforeModuleStart)
{
    const std::vector cRuntime0Components = {
        CreateInstanceStatus(CreateInstanceInfo("item1", 1, "1.0.0", "runtime0"), InstanceStateEnum::eActive,
            UpdateItemTypeEnum::eComponent, true),
    };

    const auto cPersistentComponent = static_cast<const InstanceIdent&>(cRuntime0Components[0]);

    EXPECT_CALL(mRuntime0, Start).WillOnce(Invoke([&]() {
        mLauncher.OnInstancesStatusesReceived(
            Array<InstanceStatus>(cRuntime0Components.data(), cRuntime0Components.size()));

        return ErrorEnum::eNone;
    }));

    std::promise<void> startInstancePromise;

    EXPECT_CALL(mRuntime0, StartInstance).WillOnce(Invoke([&](const InstanceInfo& info, InstanceStatus& status) {
        EXPECT_EQ(static_cast<const InstanceIdent&>(info), cPersistentComponent);
        EXPECT_TRUE(info.mPersistent);

        status = cRuntime0Components[0];

        if (startInstancePromise.get_future().wait_for(std::chrono::seconds(5)) == std::future_status::timeout) {
            return ErrorEnum::eTimeout;
        }

        return ErrorEnum::eNone;
    }));

    auto err = mLauncher.Init(mAllocator, GetRuntimesArray(), mImageManager, mItemStatusProvider, mStatusHandler,
        mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection, mNetworkManager, mInstanceIDProvider,
        mResourceInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mStatusHandler.WaitStatuses(mReceivedStatuses, Time::cSeconds);
    EXPECT_EQ(err, ErrorEnum::eTimeout) << tests::utils::ErrorToStr(err);

    startInstancePromise.set_value();

    err = mLauncher.GetInstancesStatuses(mReceivedStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), 1);
    EXPECT_EQ(mReceivedStatuses[0], cRuntime0Components[0]);

    // The node instances statuses are set once the module start is finished.
    err = mStatusHandler.WaitStatuses(mReceivedStatuses, Time::cSeconds);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), 1);
    EXPECT_EQ(mReceivedStatuses[0], cRuntime0Components[0]);

    EXPECT_CALL(mRuntime0, StopInstance(cPersistentComponent, _)).Times(0);

    err = mLauncher.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, LauncherStartsStoredInstancesOnModuleStart)
{
    const std::vector cStoredInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
        CreateInstanceInfo("item1", 1, "1.0.0", "runtime1"),
    };
    const std::vector cExpectedStatuses = {
        CreateInstanceStatus(cStoredInfos[0], InstanceStateEnum::eActive),
        CreateInstanceStatus(cStoredInfos[1], InstanceStateEnum::eActive),
    };

    mStorage.Init(cStoredInfos);

    auto err = mLauncher.Init(mAllocator, GetRuntimesArray(), mImageManager, mItemStatusProvider, mStatusHandler,
        mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection, mNetworkManager, mInstanceIDProvider,
        mResourceInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_CALL(mRuntime0, StartInstance).WillOnce(Invoke([](const InstanceInfo& instance, InstanceStatus& status) {
        SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

        return ErrorEnum::eNone;
    }));

    EXPECT_CALL(mRuntime1, StartInstance).WillOnce(Invoke([](const InstanceInfo& instance, InstanceStatus& status) {
        SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

        return ErrorEnum::eNone;
    }));

    err = mLauncher.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.GetInstancesStatuses(mReceivedStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), cStoredInfos.size());

    for (size_t i = 0; i < mReceivedStatuses.Size(); ++i) {
        EXPECT_EQ(mReceivedStatuses[i], cExpectedStatuses[i]);
    }

    EXPECT_CALL(mRuntime0, StopInstance(static_cast<const InstanceIdent&>(cStoredInfos[0]), _))
        .WillOnce(Return(ErrorEnum::eNone));
    EXPECT_CALL(mRuntime1, StopInstance(static_cast<const InstanceIdent&>(cStoredInfos[1]), _))
        .WillOnce(Return(ErrorEnum::eNone));

    err = mLauncher.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, StartNetworks_FlushFailure_FailsInstance)
{
    const std::vector cStoredInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
        CreateInstanceInfo("item1", 1, "1.0.0", "runtime1"),
    };

    mStorage.Init(cStoredInfos);

    auto err = mLauncher.Init(mAllocator, GetRuntimesArray(), mImageManager, mItemStatusProvider, mStatusHandler,
        mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection, mNetworkManager, mInstanceIDProvider,
        mResourceInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_CALL(mInstanceIDProvider, GetInstanceID)
        .WillRepeatedly(Invoke([](const InstanceIdent& instance, String& instanceID) {
            instanceID = instance.mItemID;

            return ErrorEnum::eNone;
        }));

    EXPECT_CALL(mNetworkManager, FlushBatch(_))
        .WillRepeatedly(DoAll(WithArg<0>([](auto& failedInstanceIDs) { failedInstanceIDs.PushBack("item0"); }),
            Return(ErrorEnum::eNone)));

    EXPECT_CALL(mNetworkManager, StopInstanceNetwork(String("item0"), _))
        .Times(AtLeast(1))
        .WillRepeatedly(Return(ErrorEnum::eNone));

    EXPECT_CALL(mRuntime1, StartInstance).WillOnce(Invoke([](const InstanceInfo& instance, InstanceStatus& status) {
        SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

        return ErrorEnum::eNone;
    }));

    err = mLauncher.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.GetInstancesStatuses(mReceivedStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), cStoredInfos.size());

    for (const auto& status : mReceivedStatuses) {
        if (status.mItemID == "item0") {
            EXPECT_EQ(status.mState, InstanceStateEnum::eFailed);
        } else {
            EXPECT_EQ(status.mState, InstanceStateEnum::eActive);
        }
    }

    EXPECT_CALL(mRuntime0, StopInstance(static_cast<const InstanceIdent&>(cStoredInfos[0]), _))
        .WillOnce(Return(ErrorEnum::eNone));
    EXPECT_CALL(mRuntime1, StopInstance(static_cast<const InstanceIdent&>(cStoredInfos[1]), _))
        .WillOnce(Return(ErrorEnum::eNone));

    err = mLauncher.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, StopInstancesWithExpiredOfflineTTL)
{
    const std::vector cStoredInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
        CreateInstanceInfo("item1", 1, "1.0.0", "runtime1"),
    };
    const std::vector cExpectedStatuses = {
        CreateInstanceStatus(cStoredInfos[0], InstanceStateEnum::eActive),
        CreateInstanceStatus(cStoredInfos[1], InstanceStateEnum::eActive),
    };

    mItemConfig.mOfflineTTL = Time::cMilliseconds;
    EXPECT_CALL(mOCISpec, LoadItemConfig)
        .WillRepeatedly(DoAll(SetArgReferee<1>(mItemConfig), Return(ErrorEnum::eNone)));

    mStorage.Init(cStoredInfos);

    auto err = mLauncher.Init(mAllocator, GetRuntimesArray(), mImageManager, mItemStatusProvider, mStatusHandler,
        mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection, mNetworkManager, mInstanceIDProvider,
        mResourceInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_CALL(mRuntime0, StartInstance).WillOnce(Invoke([](const InstanceInfo& instance, InstanceStatus& status) {
        SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

        return ErrorEnum::eNone;
    }));

    EXPECT_CALL(mRuntime1, StartInstance).WillOnce(Invoke([](const InstanceInfo& instance, InstanceStatus& status) {
        SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

        return ErrorEnum::eNone;
    }));

    err = mLauncher.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.GetInstancesStatuses(mReceivedStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), cStoredInfos.size());

    for (size_t i = 0; i < mReceivedStatuses.Size(); ++i) {
        EXPECT_EQ(mReceivedStatuses[i], cExpectedStatuses[i]);
    }

    std::promise<void> stop0promise;
    std::promise<void> stop1promise;

    EXPECT_CALL(mRuntime0, StopInstance(static_cast<const InstanceIdent&>(cStoredInfos[0]), _))
        .WillOnce(Invoke([&](const InstanceIdent& instance, InstanceStatus& status) {
            SetInstanceStatus(instance, InstanceStateEnum::eInactive, status);

            stop0promise.set_value();

            return ErrorEnum::eNone;
        }));
    EXPECT_CALL(mRuntime1, StopInstance(static_cast<const InstanceIdent&>(cStoredInfos[1]), _))
        .WillOnce(Invoke([&](const InstanceIdent& instance, InstanceStatus& status) {
            SetInstanceStatus(instance, InstanceStateEnum::eInactive, status);

            stop1promise.set_value();

            return ErrorEnum::eNone;
        }));

    mCloudConnectionListener->OnDisconnect();

    ASSERT_TRUE(stop0promise.get_future().wait_for(std::chrono::seconds(5)) == std::future_status::ready)
        << "Runtime0 StopInstance was not called";
    ASSERT_TRUE(stop1promise.get_future().wait_for(std::chrono::seconds(5)) == std::future_status::ready)
        << "Runtime1 StopInstance was not called";

    EXPECT_CALL(mRuntime0, StopInstance(static_cast<const InstanceIdent&>(cStoredInfos[0]), _))
        .WillOnce(Return(ErrorEnum::eNone));
    EXPECT_CALL(mRuntime1, StopInstance(static_cast<const InstanceIdent&>(cStoredInfos[1]), _))
        .WillOnce(Return(ErrorEnum::eNone));

    err = mLauncher.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, StopInstancesWithExpiredOfflineTTLOnModuleStart)
{
    const std::vector cStoredInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
    };

    mItemConfig.mOfflineTTL = Time::cMilliseconds;
    EXPECT_CALL(mOCISpec, LoadItemConfig)
        .WillRepeatedly(DoAll(SetArgReferee<1>(mItemConfig), Return(ErrorEnum::eNone)));
    EXPECT_CALL(mCloudConnection, IsConnected).WillRepeatedly(Return(false));

    mStorage.Init(cStoredInfos);

    auto err = mLauncher.Init(mAllocator, GetRuntimesArray(), mImageManager, mItemStatusProvider, mStatusHandler,
        mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection, mNetworkManager, mInstanceIDProvider,
        mResourceInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    std::promise<void> stopPromise;

    EXPECT_CALL(mRuntime0, StartInstance).WillOnce(Invoke([](const InstanceInfo& instance, InstanceStatus& status) {
        SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

        return ErrorEnum::eNone;
    }));
    EXPECT_CALL(mRuntime0, StopInstance(static_cast<const InstanceIdent&>(cStoredInfos[0]), _))
        .WillOnce(Invoke([&](const InstanceIdent& instance, InstanceStatus& status) {
            SetInstanceStatus(instance, InstanceStateEnum::eInactive, status);

            stopPromise.set_value();

            return ErrorEnum::eNone;
        }))
        .WillRepeatedly(Return(ErrorEnum::eNone));

    // The unit is offline on module start, so the instance is stopped when its offline TTL expires.
    err = mLauncher.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_TRUE(stopPromise.get_future().wait_for(std::chrono::seconds(5)) == std::future_status::ready)
        << "Runtime0 StopInstance was not called";

    err = mLauncher.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, InstallUpdateItemFailed)
{
    const std::vector cInstanceInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
        CreateInstanceInfo("item0", 1, "1.0.0", "runtime0"),
        CreateInstanceInfo("item0", 2, "2.0.0", "runtime1"),
    };
    const Array<InstanceInfo> cInstances(cInstanceInfos.data(), cInstanceInfos.size());
    const Error               cInstallError(ErrorEnum::eFailed, "update item install failed");

    auto err = mLauncher.Init(mAllocator, GetRuntimesArray(), mImageManager, mItemStatusProvider, mStatusHandler,
        mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection, mNetworkManager, mInstanceIDProvider,
        mResourceInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.GetInstancesStatuses(mReceivedStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_CALL(mImageManager, InstallItem).Times(2).WillRepeatedly(Invoke([&](const auto& item) {
        return item.mVersion == "1.0.0" ? cInstallError : Error(ErrorEnum::eNone);
    }));
    EXPECT_CALL(mRuntime0, StartInstance).Times(0);
    EXPECT_CALL(mRuntime1, StartInstance).WillOnce(Invoke([](const InstanceInfo& instance, InstanceStatus& status) {
        SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

        return ErrorEnum::eNone;
    }));
    EXPECT_CALL(mNetworkManager, CreateInstanceNetwork).Times(1).WillOnce(Return(ErrorEnum::eNone));
    EXPECT_CALL(mNetworkManager, StartInstanceNetwork).Times(1).WillOnce(Return(ErrorEnum::eNone));

    err = UpdateInstances({}, cInstances);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
    err = mStatusHandler.WaitStatuses(mReceivedStatuses, cWaitTimeout);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
    err = mLauncher.GetInstancesStatuses(mReceivedStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
    ASSERT_EQ(mReceivedStatuses.Size(), cInstances.Size());

    for (const auto& status : mReceivedStatuses) {
        if (status.mVersion == "1.0.0") {
            EXPECT_EQ(status.mState, InstanceStateEnum::eFailed);
            EXPECT_EQ(status.mError, cInstallError);
        } else {
            EXPECT_EQ(status.mState, InstanceStateEnum::eActive);
        }
    }

    ASSERT_TRUE(Mock::VerifyAndClearExpectations(&mImageManager));
    ASSERT_TRUE(Mock::VerifyAndClearExpectations(&mRuntime0));

    // The running instance is kept in the desired set, so it is processed again, but not prepared again.
    EXPECT_CALL(mImageManager, InstallItem).Times(2).WillRepeatedly(Return(ErrorEnum::eNone));
    EXPECT_CALL(mRuntime0, StartInstance)
        .Times(2)
        .WillRepeatedly(Invoke([](const InstanceInfo& instance, InstanceStatus& status) {
            SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

            return ErrorEnum::eNone;
        }));
    EXPECT_CALL(mRuntime1, StartInstance).WillOnce(Invoke([](const InstanceInfo& instance, InstanceStatus& status) {
        SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

        return ErrorEnum::eNone;
    }));
    EXPECT_CALL(mNetworkManager, CreateInstanceNetwork).Times(2).WillRepeatedly(Return(ErrorEnum::eNone));
    EXPECT_CALL(mNetworkManager, StartInstanceNetwork).Times(3).WillRepeatedly(Return(ErrorEnum::eNone));

    err = UpdateInstances({}, Array<InstanceInfo>(cInstanceInfos.data(), 2));
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
    err = mStatusHandler.WaitStatuses(mReceivedStatuses, cWaitTimeout);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
    err = mLauncher.GetInstancesStatuses(mReceivedStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
    ASSERT_EQ(mReceivedStatuses.Size(), cInstances.Size());
    for (const auto& status : mReceivedStatuses) {
        EXPECT_EQ(status.mState, InstanceStateEnum::eActive);
        EXPECT_TRUE(status.mError.IsNone());
    }

    EXPECT_CALL(mRuntime0, StopInstance).Times(2).WillRepeatedly(Return(ErrorEnum::eNone));
    EXPECT_CALL(mRuntime1, StopInstance).WillOnce(Return(ErrorEnum::eNone));
    EXPECT_CALL(mRuntime0, Stop).WillOnce(Return(ErrorEnum::eNone));
    err = mLauncher.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, InstalledItemsReadFailedAndFailedInstanceRemoved)
{
    const std::vector cInstanceInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
        CreateInstanceInfo("item1", 1, "1.0.0", "runtime1"),
    };
    const Array<InstanceInfo> cInstances(cInstanceInfos.data(), cInstanceInfos.size());

    auto err = mLauncher.Init(mAllocator, GetRuntimesArray(), mImageManager, mItemStatusProvider, mStatusHandler,
        mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection, mNetworkManager, mInstanceIDProvider,
        mResourceInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
    err = mLauncher.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
    err = mLauncher.GetInstancesStatuses(mReceivedStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_CALL(mItemStatusProvider, GetItemsStatuses).WillOnce(Invoke([](Array<UpdateItemStatus>& statuses) {
        UpdateItemStatus installed;

        installed.mItemID  = "item0";
        installed.mVersion = "1.0.0";
        installed.mState   = ItemStateEnum::eInstalled;

        (void)statuses.PushBack(installed);

        return ErrorEnum::eFailed;
    }));
    EXPECT_CALL(mImageManager, InstallItem).Times(2).WillRepeatedly(Invoke([](const auto& item) {
        return item.mID == "item0" ? ErrorEnum::eFailed : ErrorEnum::eNone;
    }));
    EXPECT_CALL(mRuntime0, StartInstance).Times(0);
    EXPECT_CALL(mRuntime1, StartInstance).WillOnce(Invoke([](const InstanceInfo& instance, InstanceStatus& status) {
        SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

        return ErrorEnum::eNone;
    }));

    err = UpdateInstances({}, cInstances);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
    err = mStatusHandler.WaitStatuses(mReceivedStatuses, cWaitTimeout);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
    err = mLauncher.GetInstancesStatuses(mReceivedStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
    ASSERT_EQ(mReceivedStatuses.Size(), 2);
    for (const auto& status : mReceivedStatuses) {
        EXPECT_EQ(status.mState, status.mItemID == "item0" ? InstanceStateEnum::eFailed : InstanceStateEnum::eActive);
    }

    auto storedInstances = std::make_unique<InstanceInfoArray>();
    err                  = mStorage.GetAllInstancesInfos(*storedInstances);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
    ASSERT_EQ(storedInstances->Size(), 1);
    EXPECT_EQ((*storedInstances)[0].mItemID, "item1");

    EXPECT_CALL(mRuntime0, StopInstance).WillOnce(Return(ErrorEnum::eNotFound));
    EXPECT_CALL(mNetworkManager, ReleaseInstanceNetwork).WillOnce(Return(ErrorEnum::eNone));
    EXPECT_CALL(mItemStatusProvider, GetItemsStatuses).WillOnce(Return(ErrorEnum::eNone));
    // The running instance is kept in the desired set, so it is processed again.
    EXPECT_CALL(mImageManager, InstallItem).WillOnce(Return(ErrorEnum::eNone));
    EXPECT_CALL(mRuntime1, StartInstance).WillOnce(Invoke([](const InstanceInfo& instance, InstanceStatus& status) {
        SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

        return ErrorEnum::eNone;
    }));
    const InstanceIdent cStopInstance = cInstanceInfos[0];
    err                               = UpdateInstances(Array<InstanceIdent>(&cStopInstance, 1), {});
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
    err = mStatusHandler.WaitStatuses(mReceivedStatuses, cWaitTimeout);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
    err = mLauncher.GetInstancesStatuses(mReceivedStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
    ASSERT_EQ(mReceivedStatuses.Size(), 1);
    EXPECT_EQ(mReceivedStatuses[0].mItemID, "item1");
    EXPECT_EQ(mReceivedStatuses[0].mState, InstanceStateEnum::eActive);

    EXPECT_CALL(mRuntime1, StopInstance).WillOnce(Return(ErrorEnum::eNone));
    err = mLauncher.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, RunInstancesReturnsInitialStatuses)
{
    const std::vector cStoredInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
        CreateInstanceInfo("item1", 1, "1.0.0", "runtime0"),
        CreateInstanceInfo("item2", 2, "1.0.0", "runtime0"),
    };
    auto       modifiedInfo = cStoredInfos[1];
    const auto cNewInfo     = CreateInstanceInfo("item3", 3, "1.0.0", "runtime1");

    modifiedInfo.mUID = cStoredInfos[1].mUID + 1;

    mStorage.Init(cStoredInfos);

    ExpectInstanceIDs();
    ExpectStartStopInstances();

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    // The instance that isn't in the desired set is stopped.
    EXPECT_CALL(mRuntime0, StopInstance(static_cast<const InstanceIdent&>(cStoredInfos[2]), _))
        .WillOnce(Return(ErrorEnum::eNone))
        .RetiresOnSaturation();
    // The modified instance is restarted.
    EXPECT_CALL(mRuntime0, StopInstance(static_cast<const InstanceIdent&>(cStoredInfos[1]), _))
        .WillOnce(Return(ErrorEnum::eNone))
        .RetiresOnSaturation();

    const std::vector cInstances = {cStoredInfos[0], modifiedInfo, cNewInfo};

    mStatusHandler.ClearStatuses();

    auto err = mLauncher.RunInstances(Array<InstanceInfo>(cInstances.data(), cInstances.size()), mRunStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mRunStatuses.Size(), cInstances.size());

    for (const auto& [info, state] : std::vector<std::pair<InstanceInfo, InstanceStateEnum>> {
             {cStoredInfos[0], InstanceStateEnum::eActive},
             {modifiedInfo, InstanceStateEnum::eActivating},
             {cNewInfo, InstanceStateEnum::eActivating},
         }) {
        const auto* status = FindStatus(info, mRunStatuses);
        ASSERT_NE(status, nullptr) << info;

        EXPECT_EQ(status->mState, state) << info;
        EXPECT_EQ(status->mRuntimeID, info.mRuntimeID) << info;
    }

    EXPECT_EQ(FindStatus(cStoredInfos[2], mRunStatuses), nullptr);

    err = mStatusHandler.WaitStatuses(mReceivedStatuses, cWaitTimeout);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), cInstances.size());

    for (const auto& info : cInstances) {
        const auto* status = FindStatus(info);
        ASSERT_NE(status, nullptr) << info;

        EXPECT_EQ(status->mState, InstanceStateEnum::eActive) << info;
    }

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, RunInstancesDoesNotRestartInstanceWithModifiedPriority)
{
    const std::vector cStoredInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
    };
    auto modifiedInfo = cStoredInfos[0];

    modifiedInfo.mPriority = cStoredInfos[0].mPriority + 1;

    mStorage.Init(cStoredInfos);

    ExpectInstanceIDs();
    ExpectStartStopInstances();

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    // The running instance isn't stopped.
    EXPECT_CALL(mRuntime0, StopInstance).Times(0);
    EXPECT_CALL(mItemStatusProvider, GetItemsStatuses).WillRepeatedly(Invoke(ItemsInstalled({"item0"})));

    const std::vector cInstances = {modifiedInfo};

    mStatusHandler.ClearStatuses();

    auto err = mLauncher.RunInstances(Array<InstanceInfo>(cInstances.data(), cInstances.size()), mRunStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mRunStatuses.Size(), 1);
    EXPECT_EQ(mRunStatuses[0].mState, InstanceStateEnum::eActive);

    err = mStatusHandler.WaitStatuses(mReceivedStatuses, cWaitTimeout);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), 1);
    EXPECT_EQ(mReceivedStatuses[0].mState, InstanceStateEnum::eActive);

    EXPECT_CALL(mRuntime0, StopInstance).WillRepeatedly(Return(ErrorEnum::eNone));

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, RunInstancesKeepsPersistentInstances)
{
    auto       persistentInfo = CreateInstanceInfo("component", 0, "1.0.0", "runtime1", UpdateItemTypeEnum::eComponent);
    const auto cServiceInfo   = CreateInstanceInfo("item0", 0, "1.0.0", "runtime0");

    persistentInfo.mPersistent = true;

    mStorage.Init({persistentInfo, cServiceInfo});

    ExpectInstanceIDs();
    ExpectStartStopInstances();

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    EXPECT_CALL(mRuntime0, StopInstance(static_cast<const InstanceIdent&>(cServiceInfo), _))
        .WillOnce(Return(ErrorEnum::eNone));
    EXPECT_CALL(mRuntime1, StopInstance).Times(0);

    mStatusHandler.ClearStatuses();

    auto err = mLauncher.RunInstances({}, mRunStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mRunStatuses.Size(), 1);
    EXPECT_EQ(static_cast<const InstanceIdent&>(mRunStatuses[0]), persistentInfo);
    EXPECT_TRUE(mRunStatuses[0].mPersistent);

    err = mStatusHandler.WaitStatuses(mReceivedStatuses, cWaitTimeout);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), 1);
    EXPECT_EQ(static_cast<const InstanceIdent&>(mReceivedStatuses[0]), persistentInfo);

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, UpdateInstances)
{
    const std::vector cStoredInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
    };
    const std::vector cStartInstanceInfos = {
        CreateInstanceInfo("item1", 1, "1.0.0", "runtime0"),
        CreateInstanceInfo("item2", 2, "1.0.0", "runtime1"),
    };
    const Array<InstanceInfo>  cStartInstances(&cStartInstanceInfos.front(), cStartInstanceInfos.size());
    const Array<InstanceIdent> cStopInstances(&static_cast<const InstanceIdent&>(cStoredInfos.front()), 1);

    mStorage.Init(cStoredInfos);

    auto err = mLauncher.Init(mAllocator, GetRuntimesArray(), mImageManager, mItemStatusProvider, mStatusHandler,
        mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection, mNetworkManager, mInstanceIDProvider,
        mResourceInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_CALL(mRuntime0, StartInstance).WillOnce(Invoke([](const InstanceInfo& instance, InstanceStatus& status) {
        SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

        return ErrorEnum::eNone;
    }));

    EXPECT_CALL(mItemStatusProvider, GetItemsStatuses).WillOnce(Return(ErrorEnum::eNone));

    err = mLauncher.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.GetInstancesStatuses(mReceivedStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), cStoredInfos.size());

    for (size_t i = 0; i < mReceivedStatuses.Size(); ++i) {
        EXPECT_EQ(mReceivedStatuses[i], CreateInstanceStatus(cStoredInfos[i], InstanceStateEnum::eActive));
    }

    EXPECT_CALL(mRuntime0, StopInstance).WillOnce(Invoke([](const InstanceIdent& instance, InstanceStatus& status) {
        SetInstanceStatus(instance, InstanceStateEnum::eInactive, status);

        return ErrorEnum::eNone;
    }));

    EXPECT_CALL(mRuntime0, StartInstance).WillOnce(Invoke([](const InstanceInfo& instance, InstanceStatus& status) {
        SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

        return ErrorEnum::eNone;
    }));

    EXPECT_CALL(mRuntime1, StartInstance).WillOnce(Invoke([](const InstanceInfo& instance, InstanceStatus& status) {
        SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

        return ErrorEnum::eNone;
    }));

    EXPECT_CALL(mImageManager, RemoveItem(cStoredInfos[0].mItemID, cStoredInfos[0].mVersion))
        .WillOnce(Return(ErrorEnum::eNone));

    EXPECT_CALL(mImageManager, InstallItem).WillRepeatedly(Invoke([&](const imagemanager::UpdateItemInfo& itemInfo) {
        auto it = std::find_if(
            cStartInstanceInfos.begin(), cStartInstanceInfos.end(), [&itemInfo](const InstanceInfo& info) {
                return info.mItemID == itemInfo.mID && info.mVersion == itemInfo.mVersion;
            });

        EXPECT_NE(it, cStartInstanceInfos.end());

        return ErrorEnum::eNone;
    }));

    err = UpdateInstances(cStopInstances, cStartInstances);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mStatusHandler.WaitStatuses(mReceivedStatuses, cWaitTimeout);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), cStartInstances.Size());

    for (size_t i = 0; i < cStartInstances.Size(); ++i) {
        EXPECT_EQ(mReceivedStatuses[i], CreateInstanceStatus(cStartInstances[i], InstanceStateEnum::eActive));
    }

    auto storedData = std::make_unique<InstanceInfoArray>();

    err = mStorage.GetAllInstancesInfos(*storedData);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    storedData->Sort([](const InstanceInfo& a, const InstanceInfo& b) {
        return static_cast<const InstanceIdent&>(a) < static_cast<const InstanceIdent&>(b);
    });

    EXPECT_EQ(*storedData, Array<InstanceInfo>(&cStartInstanceInfos.front(), cStartInstanceInfos.size()));

    for (const auto& expectedStopInstance : cStartInstances) {
        if (expectedStopInstance.mRuntimeID == "runtime0") {
            EXPECT_CALL(mRuntime0, StopInstance(static_cast<const InstanceIdent&>(expectedStopInstance), _))
                .WillOnce(Return(ErrorEnum::eNone));
        } else if (expectedStopInstance.mRuntimeID == "runtime1") {
            EXPECT_CALL(mRuntime1, StopInstance(static_cast<const InstanceIdent&>(expectedStopInstance), _))
                .WillOnce(Return(ErrorEnum::eNone));
        }
    }

    err = mLauncher.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, UpdateInstancesRestartsInstancesWithModifiedParams)
{
    const std::vector cStoredInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
    };
    std::vector               startInstanceInfos = {cStoredInfos[0]};
    const Array<InstanceInfo> cStartInstances(&startInstanceInfos.front(), startInstanceInfos.size());

    // Modify first instance parameters to force restart
    startInstanceInfos[0].mMonitoringParams.EmplaceValue();
    startInstanceInfos[0].mMonitoringParams->mAlertRules.EmplaceValue();

    mStorage.Init(cStoredInfos);

    auto err = mLauncher.Init(mAllocator, GetRuntimesArray(), mImageManager, mItemStatusProvider, mStatusHandler,
        mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection, mNetworkManager, mInstanceIDProvider,
        mResourceInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_CALL(mRuntime0, StartInstance).WillOnce(Invoke([](const InstanceInfo& instance, InstanceStatus& status) {
        SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

        return ErrorEnum::eNone;
    }));

    EXPECT_CALL(mItemStatusProvider, GetItemsStatuses).WillOnce(Return(ErrorEnum::eNone));

    err = mLauncher.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.GetInstancesStatuses(mReceivedStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), cStoredInfos.size());

    for (size_t i = 0; i < mReceivedStatuses.Size(); ++i) {
        EXPECT_EQ(mReceivedStatuses[i], CreateInstanceStatus(cStoredInfos[i], InstanceStateEnum::eActive));
    }

    EXPECT_CALL(mRuntime0, StopInstance).WillOnce(Invoke([](const InstanceIdent& instance, InstanceStatus& status) {
        SetInstanceStatus(instance, InstanceStateEnum::eInactive, status);

        return ErrorEnum::eNone;
    }));

    EXPECT_CALL(mRuntime0, StartInstance).WillOnce(Invoke([](const InstanceInfo& instance, InstanceStatus& status) {
        SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

        return ErrorEnum::eNone;
    }));

    err = UpdateInstances({}, cStartInstances);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mStatusHandler.WaitStatuses(mReceivedStatuses, cWaitTimeout);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), 1);

    EXPECT_EQ(mReceivedStatuses[0],
        CreateInstanceStatus(
            cStoredInfos[0], cStoredInfos[0].mVersion, cStoredInfos[0].mRuntimeID, InstanceStateEnum::eActive));

    auto storedData = std::make_unique<InstanceInfoArray>();

    err = mStorage.GetAllInstancesInfos(*storedData);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    storedData->Sort([](const InstanceInfo& a, const InstanceInfo& b) {
        return static_cast<const InstanceIdent&>(a) < static_cast<const InstanceIdent&>(b);
    });

    EXPECT_EQ(*storedData, cStartInstances);

    EXPECT_CALL(mRuntime0, StopInstance(mReceivedStatuses[0], _)).WillOnce(Return(ErrorEnum::eNone));

    err = mLauncher.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, UpdateInstancesInstallsOnlyNotInstalledItems)
{
    const std::vector cStartInstanceInfos = {
        CreateInstanceInfo("item1", 1, "1.0.0", "runtime0"),
        CreateInstanceInfo("item2", 2, "1.0.0", "runtime1"),
    };
    const Array<InstanceInfo> cStartInstances(&cStartInstanceInfos.front(), cStartInstanceInfos.size());

    auto err = mLauncher.Init(mAllocator, GetRuntimesArray(), mImageManager, mItemStatusProvider, mStatusHandler,
        mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection, mNetworkManager, mInstanceIDProvider,
        mResourceInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.GetInstancesStatuses(mReceivedStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), 0);

    const auto startInstance = [](const InstanceInfo& instance, InstanceStatus& status) {
        SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

        return ErrorEnum::eNone;
    };

    EXPECT_CALL(mRuntime0, StartInstance).WillOnce(Invoke(startInstance));
    EXPECT_CALL(mRuntime1, StartInstance).WillOnce(Invoke(startInstance));

    // The reported versions which are not installed, e.g. removed and kept in the cache, are installed.
    EXPECT_CALL(mItemStatusProvider, GetItemsStatuses).WillOnce(Invoke([](Array<UpdateItemStatus>& statuses) {
        UpdateItemStatus removed;

        removed.mItemID  = "item1";
        removed.mVersion = "1.0.0";
        removed.mState   = ItemStateEnum::eRemoved;

        UpdateItemStatus installed;

        installed.mItemID  = "item2";
        installed.mVersion = "1.0.0";
        installed.mState   = ItemStateEnum::eInstalled;

        EXPECT_TRUE(statuses.PushBack(removed).IsNone());
        EXPECT_TRUE(statuses.PushBack(installed).IsNone());

        return ErrorEnum::eNone;
    }));

    EXPECT_CALL(mImageManager, InstallItem).WillOnce(Invoke([](const imagemanager::UpdateItemInfo& itemInfo) {
        EXPECT_EQ(itemInfo.mID, "item1");

        return ErrorEnum::eNone;
    }));

    err = UpdateInstances({}, cStartInstances);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mStatusHandler.WaitStatuses(mReceivedStatuses, cWaitTimeout);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_CALL(mRuntime0, StopInstance(static_cast<const InstanceIdent&>(cStartInstanceInfos[0]), _))
        .WillOnce(Return(ErrorEnum::eNone));
    EXPECT_CALL(mRuntime1, StopInstance(static_cast<const InstanceIdent&>(cStartInstanceInfos[1]), _))
        .WillOnce(Return(ErrorEnum::eNone));

    err = mLauncher.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, StopCancelsItemsBeingInstalled)
{
    auto err = mLauncher.Init(mAllocator, GetRuntimesArray(), mImageManager, mItemStatusProvider, mStatusHandler,
        mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection, mNetworkManager, mInstanceIDProvider,
        mResourceInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_CALL(mImageManager, Cancel).WillOnce(Return(ErrorEnum::eNone));

    err = mLauncher.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, StopCancelsItemsRequestedAfterCancel)
{
    const std::vector cStartInstanceInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
    };
    const Array<InstanceInfo> cStartInstances(&cStartInstanceInfos.front(), cStartInstanceInfos.size());

    auto err = mLauncher.Init(mAllocator, GetRuntimesArray(), mImageManager, mItemStatusProvider, mStatusHandler,
        mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection, mNetworkManager, mInstanceIDProvider,
        mResourceInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.GetInstancesStatuses(mReceivedStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    std::promise<void> launchStarted;
    std::promise<void> cancelCalled;
    auto               cancelCalledFuture = cancelCalled.get_future();

    // The launch reaches the install after Stop has canceled the image manager.
    EXPECT_CALL(mItemStatusProvider, GetItemsStatuses).WillOnce(Invoke([&](Array<UpdateItemStatus>&) {
        launchStarted.set_value();
        cancelCalledFuture.wait();

        return ErrorEnum::eNone;
    }));
    EXPECT_CALL(mImageManager, Cancel).WillOnce(Invoke([&cancelCalled]() {
        cancelCalled.set_value();

        return ErrorEnum::eNone;
    }));
    EXPECT_CALL(mImageManager, InstallItem).Times(0);
    EXPECT_CALL(mRuntime0, StartInstance).Times(0);
    EXPECT_CALL(mRuntime0, StopInstance).WillOnce(Return(ErrorEnum::eNone));

    err = UpdateInstances({}, cStartInstances);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    launchStarted.get_future().wait();

    err = mLauncher.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mStatusHandler.WaitStatuses(mReceivedStatuses, cWaitTimeout);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), 1);
    EXPECT_EQ(mReceivedStatuses[0].mState, InstanceStateEnum::eFailed);
    EXPECT_TRUE(mReceivedStatuses[0].mError.Is(ErrorEnum::eCanceled))
        << tests::utils::ErrorToStr(mReceivedStatuses[0].mError);
}

TEST_F(LauncherTest, RecoversItemsOfInstancesFailedWithIntegrityError)
{
    const std::vector cStartInstanceInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
        CreateInstanceInfo("item0", 1, "1.0.0", "runtime0"),
        CreateInstanceInfo("item1", 2, "1.0.0", "runtime1"),
    };
    const Array<InstanceInfo> cStartInstances(&cStartInstanceInfos.front(), cStartInstanceInfos.size());

    auto err = mLauncher.Init(mAllocator, GetRuntimesArray(), mImageManager, mItemStatusProvider, mStatusHandler,
        mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection, mNetworkManager, mInstanceIDProvider,
        mResourceInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.GetInstancesStatuses(mReceivedStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_CALL(mItemStatusProvider, GetItemsStatuses).WillOnce(Invoke(ItemsInstalled({"item0", "item1"})));

    std::atomic_int brokenStarts {2};

    // The first start of each item0 instance fails, as the item content is broken.
    EXPECT_CALL(mRuntime0, StartInstance)
        .Times(4)
        .WillRepeatedly(Invoke([&brokenStarts](const InstanceInfo& instance, InstanceStatus& status) {
            if (brokenStarts-- > 0) {
                return Error(ErrorEnum::eIntegrity);
            }

            SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

            return Error(ErrorEnum::eNone);
        }));
    EXPECT_CALL(mRuntime1, StartInstance).WillOnce(Invoke([](const InstanceInfo& instance, InstanceStatus& status) {
        SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

        return ErrorEnum::eNone;
    }));

    // The item is recovered once for all its broken instances.
    EXPECT_CALL(mImageManager, InstallItem).WillOnce(Invoke([](const imagemanager::UpdateItemInfo& itemInfo) {
        EXPECT_EQ(itemInfo.mID, "item0");
        EXPECT_EQ(itemInfo.mVersion, "1.0.0");

        return ErrorEnum::eNone;
    }));

    err = UpdateInstances({}, cStartInstances);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mStatusHandler.WaitStatuses(mReceivedStatuses, cWaitTimeout);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), cStartInstanceInfos.size());

    for (const auto& status : mReceivedStatuses) {
        EXPECT_EQ(status.mState, InstanceStateEnum::eActive) << status;
    }

    EXPECT_CALL(mRuntime0, StopInstance).WillRepeatedly(Return(ErrorEnum::eNone));
    EXPECT_CALL(mRuntime1, StopInstance).WillRepeatedly(Return(ErrorEnum::eNone));

    err = mLauncher.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, InstancesOfNotRecoveredItemFailWithRecoveryError)
{
    const std::vector cStartInstanceInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
    };
    const Array<InstanceInfo> cStartInstances(&cStartInstanceInfos.front(), cStartInstanceInfos.size());

    auto err = mLauncher.Init(mAllocator, GetRuntimesArray(), mImageManager, mItemStatusProvider, mStatusHandler,
        mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection, mNetworkManager, mInstanceIDProvider,
        mResourceInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.GetInstancesStatuses(mReceivedStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_CALL(mItemStatusProvider, GetItemsStatuses).WillOnce(Invoke(ItemsInstalled({"item0"})));
    EXPECT_CALL(mRuntime0, StartInstance).WillOnce(Return(ErrorEnum::eIntegrity));
    EXPECT_CALL(mImageManager, InstallItem).WillOnce(Return(ErrorEnum::eRuntime));

    err = UpdateInstances({}, cStartInstances);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mStatusHandler.WaitStatuses(mReceivedStatuses, cWaitTimeout);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), 1);
    EXPECT_EQ(mReceivedStatuses[0].mState, InstanceStateEnum::eFailed);
    EXPECT_TRUE(mReceivedStatuses[0].mError.Is(ErrorEnum::eRuntime)) << mReceivedStatuses[0];

    EXPECT_CALL(mRuntime0, StopInstance).WillRepeatedly(Return(ErrorEnum::eNone));

    err = mLauncher.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, RecoversItemOncePerRequest)
{
    const std::vector cStartInstanceInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
    };
    const Array<InstanceInfo> cStartInstances(&cStartInstanceInfos.front(), cStartInstanceInfos.size());

    auto err = mLauncher.Init(mAllocator, GetRuntimesArray(), mImageManager, mItemStatusProvider, mStatusHandler,
        mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection, mNetworkManager, mInstanceIDProvider,
        mResourceInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.GetInstancesStatuses(mReceivedStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_CALL(mItemStatusProvider, GetItemsStatuses).WillOnce(Invoke(ItemsInstalled({"item0"})));

    // The CM copy is broken as well, so the second start fails again.
    EXPECT_CALL(mRuntime0, StartInstance).Times(2).WillRepeatedly(Return(ErrorEnum::eIntegrity));
    EXPECT_CALL(mImageManager, InstallItem).WillOnce(Return(ErrorEnum::eNone));

    err = UpdateInstances({}, cStartInstances);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mStatusHandler.WaitStatuses(mReceivedStatuses, cWaitTimeout);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), 1);
    EXPECT_EQ(mReceivedStatuses[0].mState, InstanceStateEnum::eFailed);
    EXPECT_TRUE(mReceivedStatuses[0].mError.Is(ErrorEnum::eIntegrity)) << mReceivedStatuses[0];

    EXPECT_CALL(mRuntime0, StopInstance).WillRepeatedly(Return(ErrorEnum::eNone));

    err = mLauncher.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, DoesNotRecoverItemsOfInstancesFailedWithOtherErrors)
{
    const std::vector cStartInstanceInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
    };
    const Array<InstanceInfo> cStartInstances(&cStartInstanceInfos.front(), cStartInstanceInfos.size());

    auto err = mLauncher.Init(mAllocator, GetRuntimesArray(), mImageManager, mItemStatusProvider, mStatusHandler,
        mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection, mNetworkManager, mInstanceIDProvider,
        mResourceInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.GetInstancesStatuses(mReceivedStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_CALL(mItemStatusProvider, GetItemsStatuses).WillOnce(Invoke(ItemsInstalled({"item0"})));
    EXPECT_CALL(mRuntime0, StartInstance).WillOnce(Return(ErrorEnum::eRuntime));
    EXPECT_CALL(mImageManager, InstallItem).Times(0);

    err = UpdateInstances({}, cStartInstances);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mStatusHandler.WaitStatuses(mReceivedStatuses, cWaitTimeout);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), 1);
    EXPECT_EQ(mReceivedStatuses[0].mState, InstanceStateEnum::eFailed);
    EXPECT_TRUE(mReceivedStatuses[0].mError.Is(ErrorEnum::eRuntime)) << mReceivedStatuses[0];

    EXPECT_CALL(mRuntime0, StopInstance).WillRepeatedly(Return(ErrorEnum::eNone));

    err = mLauncher.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, RecoversItemFailedOnModuleStart)
{
    const std::vector cStoredInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
    };

    mStorage.Init(cStoredInfos);

    auto err = mLauncher.Init(mAllocator, GetRuntimesArray(), mImageManager, mItemStatusProvider, mStatusHandler,
        mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection, mNetworkManager, mInstanceIDProvider,
        mResourceInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    // The start of the stored instance fails, as the item content is broken: the item is recovered on module start and
    // the instance is started again.
    EXPECT_CALL(mRuntime0, StartInstance)
        .WillOnce(Return(ErrorEnum::eIntegrity))
        .WillOnce(Invoke([](const InstanceInfo& instance, InstanceStatus& status) {
            SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

            return ErrorEnum::eNone;
        }));
    EXPECT_CALL(mImageManager, InstallItem).WillOnce(Invoke([](const imagemanager::UpdateItemInfo& itemInfo) {
        EXPECT_EQ(itemInfo.mID, "item0");
        EXPECT_EQ(itemInfo.mVersion, "1.0.0");

        return ErrorEnum::eNone;
    }));

    err = mLauncher.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    // The statuses are set when the module start recovery begins: the instance being recovered isn't failed.
    err = mStatusHandler.WaitStatuses(mReceivedStatuses, cWaitTimeout);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), 1);
    EXPECT_NE(mReceivedStatuses[0].mState, InstanceStateEnum::eFailed) << mReceivedStatuses[0];

    // The statuses are set again when the module start recovery is finished.
    err = mStatusHandler.WaitStatuses(mReceivedStatuses, cWaitTimeout);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), 1);
    EXPECT_EQ(mReceivedStatuses[0].mState, InstanceStateEnum::eActive) << mReceivedStatuses[0];

    EXPECT_CALL(mRuntime0, StopInstance).WillRepeatedly(Return(ErrorEnum::eNone));

    err = mLauncher.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, RecoversItemWithBrokenConfigs)
{
    const std::vector cStartInstanceInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
    };
    const Array<InstanceInfo> cStartInstances(&cStartInstanceInfos.front(), cStartInstanceInfos.size());

    auto err = mLauncher.Init(mAllocator, GetRuntimesArray(), mImageManager, mItemStatusProvider, mStatusHandler,
        mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection, mNetworkManager, mInstanceIDProvider,
        mResourceInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.GetInstancesStatuses(mReceivedStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_CALL(mItemStatusProvider, GetItemsStatuses).WillOnce(Invoke([](Array<UpdateItemStatus>& statuses) {
        UpdateItemStatus installed;

        installed.mItemID  = "item0";
        installed.mVersion = "1.0.0";
        installed.mState   = ItemStateEnum::eInstalled;

        EXPECT_TRUE(statuses.PushBack(installed).IsNone());

        return ErrorEnum::eNone;
    }));

    // The item config read fails, as the item content is broken, and succeeds after the item is recovered.
    EXPECT_CALL(mOCISpec, LoadItemConfig)
        .WillOnce(Return(ErrorEnum::eIntegrity))
        .WillOnce(DoAll(SetArgReferee<1>(mItemConfig), Return(ErrorEnum::eNone)));
    EXPECT_CALL(mImageManager, InstallItem).WillOnce(Invoke([](const imagemanager::UpdateItemInfo& itemInfo) {
        EXPECT_EQ(itemInfo.mID, "item0");
        EXPECT_EQ(itemInfo.mVersion, "1.0.0");

        return ErrorEnum::eNone;
    }));
    EXPECT_CALL(mRuntime0, StartInstance).WillOnce(Invoke([](const InstanceInfo& instance, InstanceStatus& status) {
        SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

        return ErrorEnum::eNone;
    }));

    err = UpdateInstances({}, cStartInstances);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mStatusHandler.WaitStatuses(mReceivedStatuses, cWaitTimeout);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), 1);
    EXPECT_EQ(mReceivedStatuses[0].mState, InstanceStateEnum::eActive) << mReceivedStatuses[0];

    EXPECT_CALL(mRuntime0, StopInstance).WillRepeatedly(Return(ErrorEnum::eNone));

    err = mLauncher.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, RecoversItemWithBrokenConfigsOncePerRequest)
{
    const std::vector cStartInstanceInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
        CreateInstanceInfo("item0", 1, "1.0.0", "runtime0"),
        CreateInstanceInfo("item0", 2, "1.0.0", "runtime0"),
    };
    const Array<InstanceInfo> cStartInstances(&cStartInstanceInfos.front(), cStartInstanceInfos.size());

    auto err = mLauncher.Init(mAllocator, GetRuntimesArray(), mImageManager, mItemStatusProvider, mStatusHandler,
        mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection, mNetworkManager, mInstanceIDProvider,
        mResourceInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.GetInstancesStatuses(mReceivedStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_CALL(mItemStatusProvider, GetItemsStatuses).WillOnce(Invoke([](Array<UpdateItemStatus>& statuses) {
        UpdateItemStatus installed;

        installed.mItemID  = "item0";
        installed.mVersion = "1.0.0";
        installed.mState   = ItemStateEnum::eInstalled;

        EXPECT_TRUE(statuses.PushBack(installed).IsNone());

        return ErrorEnum::eNone;
    }));

    std::atomic_int brokenReads {static_cast<int>(cStartInstanceInfos.size())};

    // The item config read of each instance fails at the prepare stage, as the item content is broken.
    EXPECT_CALL(mOCISpec, LoadItemConfig)
        .Times(cStartInstanceInfos.size() * 2)
        .WillRepeatedly(Invoke([this, &brokenReads](const String&, oci::ItemConfig& itemConfig) {
            if (brokenReads-- > 0) {
                return Error(ErrorEnum::eIntegrity);
            }

            itemConfig = mItemConfig;

            return Error(ErrorEnum::eNone);
        }));

    // The item is recovered once for all its instances, the start stage doesn't recover it again.
    EXPECT_CALL(mImageManager, InstallItem).WillOnce(Invoke([](const imagemanager::UpdateItemInfo& itemInfo) {
        EXPECT_EQ(itemInfo.mID, "item0");
        EXPECT_EQ(itemInfo.mVersion, "1.0.0");

        return ErrorEnum::eNone;
    }));

    std::atomic_int brokenStarts {1};

    EXPECT_CALL(mRuntime0, StartInstance)
        .Times(cStartInstanceInfos.size())
        .WillRepeatedly(Invoke([&brokenStarts](const InstanceInfo& instance, InstanceStatus& status) {
            if (brokenStarts-- > 0) {
                return Error(ErrorEnum::eIntegrity);
            }

            SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

            return Error(ErrorEnum::eNone);
        }));

    err = UpdateInstances({}, cStartInstances);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mStatusHandler.WaitStatuses(mReceivedStatuses, cWaitTimeout);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), cStartInstanceInfos.size());

    size_t numFailed = 0;

    for (const auto& status : mReceivedStatuses) {
        if (status.mState == InstanceStateEnum::eFailed) {
            EXPECT_TRUE(status.mError.Is(ErrorEnum::eIntegrity)) << status;
            numFailed++;

            continue;
        }

        EXPECT_EQ(status.mState, InstanceStateEnum::eActive) << status;
    }

    EXPECT_EQ(numFailed, 1);

    EXPECT_CALL(mRuntime0, StopInstance).WillRepeatedly(Return(ErrorEnum::eNone));

    err = mLauncher.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, ModuleStartRecoveryDoesNotBlockStatusesAndRequests)
{
    const std::vector cStoredInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
    };
    const Array<InstanceInfo> cStartInstances(&cStoredInfos.front(), cStoredInfos.size());

    mStorage.Init(cStoredInfos);

    auto err = mLauncher.Init(mAllocator, GetRuntimesArray(), mImageManager, mItemStatusProvider, mStatusHandler,
        mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection, mNetworkManager, mInstanceIDProvider,
        mResourceInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    std::promise<void> installStarted;
    std::promise<void> installReleased;
    auto               installReleasedFuture = installReleased.get_future().share();

    EXPECT_CALL(mRuntime0, StartInstance)
        .WillOnce(Return(ErrorEnum::eIntegrity))
        .WillRepeatedly(Invoke([](const InstanceInfo& instance, InstanceStatus& status) {
            SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

            return ErrorEnum::eNone;
        }));

    // The recovery waits for the CM, which is connected only after the modules started after the launcher.
    EXPECT_CALL(mImageManager, InstallItem)
        .WillOnce(Invoke([&installStarted, installReleasedFuture](const imagemanager::UpdateItemInfo&) {
            installStarted.set_value();
            installReleasedFuture.wait();

            return ErrorEnum::eNone;
        }));

    err = mLauncher.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(installStarted.get_future().wait_for(std::chrono::seconds(5)), std::future_status::ready);

    // The statuses are returned while the recovery is in progress.
    auto statuses = std::async(std::launch::async, [this]() {
        StaticArray<InstanceStatus, cMaxNumInstances> result;

        EXPECT_TRUE(mLauncher.GetInstancesStatuses(result).IsNone());

        return std::vector<InstanceStatus>(result.begin(), result.end());
    });

    ASSERT_EQ(statuses.wait_for(std::chrono::seconds(5)), std::future_status::ready);

    const auto recoveryStatuses = statuses.get();

    // The instance being recovered isn't reported as failed.
    ASSERT_EQ(recoveryStatuses.size(), 1);
    EXPECT_EQ(recoveryStatuses[0].mState, InstanceStateEnum::eActivating) << recoveryStatuses[0];
    EXPECT_TRUE(recoveryStatuses[0].mError.IsNone()) << recoveryStatuses[0];

    // The request received during the recovery waits for it instead of being rejected.
    EXPECT_CALL(mItemStatusProvider, GetItemsStatuses).WillOnce(Invoke(ItemsInstalled({"item0"})));

    auto request
        = std::async(std::launch::async, [this, &cStartInstances]() { return UpdateInstances({}, cStartInstances); });

    EXPECT_EQ(request.wait_for(std::chrono::milliseconds(200)), std::future_status::timeout);

    installReleased.set_value();

    ASSERT_EQ(request.wait_for(std::chrono::seconds(5)), std::future_status::ready);

    err = request.get();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    // The statuses of the recovery, then of the request.
    for (size_t i = 0; i < 2; ++i) {
        err = mStatusHandler.WaitStatuses(mReceivedStatuses, cWaitTimeout);
        ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

        ASSERT_EQ(mReceivedStatuses.Size(), 1);
        EXPECT_EQ(mReceivedStatuses[0].mState, InstanceStateEnum::eActive) << mReceivedStatuses[0];
    }

    EXPECT_CALL(mRuntime0, StopInstance).WillRepeatedly(Return(ErrorEnum::eNone));

    err = mLauncher.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, RecoversBrokenConfigsOnModuleStart)
{
    const std::vector cStoredInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
    };
    const Array<InstanceInfo> cStartInstances(&cStoredInfos.front(), cStoredInfos.size());

    mStorage.Init(cStoredInfos);

    auto err = mLauncher.Init(mAllocator, GetRuntimesArray(), mImageManager, mItemStatusProvider, mStatusHandler,
        mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection, mNetworkManager, mInstanceIDProvider,
        mResourceInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    // The configs read fails on the instance start, as the item content is broken. The item is recovered on module
    // start, the configs are loaded and the instance is started.
    EXPECT_CALL(mOCISpec, LoadItemConfig)
        .Times(2)
        .WillOnce(Return(ErrorEnum::eIntegrity))
        .WillOnce(DoAll(SetArgReferee<1>(mItemConfig), Return(ErrorEnum::eNone)));
    EXPECT_CALL(mImageManager, InstallItem).WillOnce(Return(ErrorEnum::eNone));
    EXPECT_CALL(mRuntime0, StartInstance)
        .Times(2)
        .WillRepeatedly(Invoke([](const InstanceInfo& instance, InstanceStatus& status) {
            SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

            return ErrorEnum::eNone;
        }));

    err = mLauncher.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    // The statuses are set when the module start recovery begins: the instance being recovered isn't failed.
    err = mStatusHandler.WaitStatuses(mReceivedStatuses, cWaitTimeout);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), 1);
    EXPECT_NE(mReceivedStatuses[0].mState, InstanceStateEnum::eFailed) << mReceivedStatuses[0];

    // The statuses are set again when the module start recovery is finished.
    err = mStatusHandler.WaitStatuses(mReceivedStatuses, cWaitTimeout);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), cStoredInfos.size());
    EXPECT_EQ(mReceivedStatuses[0].mState, InstanceStateEnum::eActive) << mReceivedStatuses[0];

    // The configs are loaded, so the next request neither prepares the running instance again nor recovers the item.
    EXPECT_CALL(mItemStatusProvider, GetItemsStatuses).WillOnce(Invoke(ItemsInstalled({"item0"})));

    err = UpdateInstances({}, cStartInstances);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mStatusHandler.WaitStatuses(mReceivedStatuses, cWaitTimeout);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), 1);
    EXPECT_EQ(mReceivedStatuses[0].mState, InstanceStateEnum::eActive) << mReceivedStatuses[0];

    EXPECT_CALL(mRuntime0, StopInstance).WillRepeatedly(Return(ErrorEnum::eNone));

    err = mLauncher.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, InstallFailureKeepsRunningInstance)
{
    const std::vector cInstanceInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
        CreateInstanceInfo("item0", 1, "1.0.0", "runtime0"),
    };
    const Error cInstallError(ErrorEnum::eIntegrity, "update item install failed");

    auto err = mLauncher.Init(mAllocator, GetRuntimesArray(), mImageManager, mItemStatusProvider, mStatusHandler,
        mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection, mNetworkManager, mInstanceIDProvider,
        mResourceInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.GetInstancesStatuses(mReceivedStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_CALL(mImageManager, InstallItem).WillOnce(Return(ErrorEnum::eNone));
    EXPECT_CALL(mRuntime0, StartInstance)
        .WillRepeatedly(Invoke([](const InstanceInfo& instance, InstanceStatus& status) {
            SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

            return ErrorEnum::eNone;
        }));

    err = UpdateInstances({}, Array<InstanceInfo>(cInstanceInfos.data(), 1));
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mStatusHandler.WaitStatuses(mReceivedStatuses, cWaitTimeout);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), 1);
    ASSERT_EQ(mReceivedStatuses[0].mState, InstanceStateEnum::eActive) << mReceivedStatuses[0];

    ASSERT_TRUE(Mock::VerifyAndClearExpectations(&mImageManager));

    // The item is installed again for the new instance and fails: the running instance keeps running.
    EXPECT_CALL(mImageManager, InstallItem).WillOnce(Return(cInstallError));

    err = UpdateInstances({}, Array<InstanceInfo>(cInstanceInfos.data(), cInstanceInfos.size()));
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mStatusHandler.WaitStatuses(mReceivedStatuses, cWaitTimeout);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), cInstanceInfos.size());

    for (const auto& status : mReceivedStatuses) {
        if (status.mInstance == cInstanceInfos[0].mInstance) {
            EXPECT_EQ(status.mState, InstanceStateEnum::eActive) << status;
            EXPECT_TRUE(status.mError.IsNone()) << status;
        } else {
            EXPECT_EQ(status.mState, InstanceStateEnum::eFailed) << status;
            EXPECT_EQ(status.mError, cInstallError) << status;
        }
    }

    EXPECT_CALL(mRuntime0, StopInstance).WillRepeatedly(Return(ErrorEnum::eNone));

    err = mLauncher.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, ParallelUpdateInstancesDoesNotInterfere)
{
    const std::vector cStartInstanceInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
        CreateInstanceInfo("item0", 1, "1.0.0", "runtime0"),
    };
    const Array<InstanceInfo> cStartFirstInstance(&cStartInstanceInfos.front(), 1);
    const Array<InstanceInfo> cStartInstances(&cStartInstanceInfos.front(), cStartInstanceInfos.size());

    auto err = mLauncher.Init(mAllocator, GetRuntimesArray(), mImageManager, mItemStatusProvider, mStatusHandler,
        mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection, mNetworkManager, mInstanceIDProvider,
        mResourceInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.GetInstancesStatuses(mReceivedStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), 0);

    std::promise<void> launchPromise;

    EXPECT_CALL(mRuntime0, StartInstance(cStartInstanceInfos[0], _))
        .WillOnce(Invoke([&launchPromise](const InstanceInfo& instance, InstanceStatus& status) {
            SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

            launchPromise.get_future().wait();

            return ErrorEnum::eNone;
        }));

    err = UpdateInstances({}, cStartFirstInstance);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = UpdateInstances({}, cStartInstances);
    ASSERT_TRUE(err.Is(ErrorEnum::eWrongState)) << tests::utils::ErrorToStr(err);

    launchPromise.set_value();

    err = mStatusHandler.WaitStatuses(mReceivedStatuses, cWaitTimeout);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), 1);
    EXPECT_EQ(mReceivedStatuses[0], CreateInstanceStatus(cStartInstanceInfos[0], InstanceStateEnum::eActive));

    EXPECT_CALL(mRuntime0, StopInstance(static_cast<const InstanceIdent&>(cStartInstanceInfos[0]), _))
        .WillOnce(Return(ErrorEnum::eNone));

    err = mLauncher.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, GetInstancesStatusesReturnsEmptyArray)
{
    auto err = mLauncher.Init(mAllocator, GetRuntimesArray(), mImageManager, mItemStatusProvider, mStatusHandler,
        mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection, mNetworkManager, mInstanceIDProvider,
        mResourceInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    auto storedData = std::make_unique<InstanceInfoArray>();

    err = mStorage.GetAllInstancesInfos(*storedData);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_TRUE(storedData->IsEmpty());

    auto statuses = std::make_unique<InstanceStatusArray>();

    err = mLauncher.GetInstancesStatuses(*statuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_TRUE(statuses->IsEmpty());
}

TEST_F(LauncherTest, GetInstancesStatuses)
{
    const std::vector cStartInstanceInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
        CreateInstanceInfo("item0", 1, "1.0.0", "runtime1"),
    };
    const Array<InstanceInfo> cStartInstances(&cStartInstanceInfos.front(), cStartInstanceInfos.size());

    auto err = mLauncher.Init(mAllocator, GetRuntimesArray(), mImageManager, mItemStatusProvider, mStatusHandler,
        mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection, mNetworkManager, mInstanceIDProvider,
        mResourceInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_CALL(mRuntime0, StartInstance(cStartInstanceInfos[0], _))
        .WillOnce(Invoke([](const InstanceInfo& instance, InstanceStatus& status) {
            SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

            return ErrorEnum::eNone;
        }));

    EXPECT_CALL(mRuntime1, StartInstance(cStartInstanceInfos[1], _))
        .WillOnce(Invoke([](const InstanceInfo& instance, InstanceStatus& status) {
            SetInstanceStatus(instance, InstanceStateEnum::eFailed, status);

            return ErrorEnum::eFailed;
        }));

    err = mLauncher.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.GetInstancesStatuses(mReceivedStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = UpdateInstances({}, cStartInstances);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mStatusHandler.WaitStatuses(mReceivedStatuses, cWaitTimeout);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    auto storedData = std::make_unique<InstanceInfoArray>();

    err = mStorage.GetAllInstancesInfos(*storedData);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_EQ(storedData->Size(), cStartInstances.Size());

    auto statuses = std::make_unique<InstanceStatusArray>();

    err = mLauncher.GetInstancesStatuses(*statuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_EQ(statuses->Size(), cStartInstances.Size());
    EXPECT_EQ((*statuses)[0], CreateInstanceStatus(cStartInstanceInfos[0], InstanceStateEnum::eActive));
    EXPECT_EQ((*statuses)[1], CreateInstanceStatus(cStartInstanceInfos[1], InstanceStateEnum::eFailed));

    EXPECT_CALL(mRuntime0, StopInstance(static_cast<const InstanceIdent&>(cStartInstanceInfos[0]), _))
        .WillOnce(Return(ErrorEnum::eNone));
    EXPECT_CALL(mRuntime1, StopInstance(static_cast<const InstanceIdent&>(cStartInstanceInfos[1]), _))
        .WillOnce(Return(ErrorEnum::eNone));

    err = mLauncher.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, GetInstanceMonitoringParams)
{
    auto startInstance = CreateInstanceInfo("item0", 0, "1.0.0", "runtime0");
    startInstance.mMonitoringParams.EmplaceValue();
    startInstance.mMonitoringParams->mAlertRules.EmplaceValue();
    startInstance.mMonitoringParams->mAlertRules->mCPU.SetValue({Time::cSeconds, 10.0, 30.0});

    const Array<InstanceInfo> cStartInstances(&startInstance, 1);

    auto err = mLauncher.Init(mAllocator, GetRuntimesArray(), mImageManager, mItemStatusProvider, mStatusHandler,
        mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection, mNetworkManager, mInstanceIDProvider,
        mResourceInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_CALL(mRuntime0, StartInstance(startInstance, _))
        .WillOnce(Invoke([](const InstanceInfo& instance, InstanceStatus& status) {
            SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

            return ErrorEnum::eNone;
        }));

    EXPECT_CALL(mRuntime1, StartInstance).Times(0);

    err = mLauncher.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.GetInstancesStatuses(mReceivedStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = UpdateInstances({}, cStartInstances);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mStatusHandler.WaitStatuses(mReceivedStatuses, cWaitTimeout);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    auto storedData = std::make_unique<InstanceInfoArray>();

    err = mStorage.GetAllInstancesInfos(*storedData);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_EQ(storedData->Size(), cStartInstances.Size());

    auto params = std::make_unique<InstanceMonitoringParams>();

    err = mLauncher.GetInstanceMonitoringParams(startInstance, *params);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_EQ(startInstance.mMonitoringParams, *params);

    params = std::make_unique<InstanceMonitoringParams>();

    err = mLauncher.GetInstanceMonitoringParams(
        InstanceIdent {"unknown", "1.0.0", "", 999, UpdateItemTypeEnum::eService}, *params);
    EXPECT_TRUE(err.Is(ErrorEnum::eNotFound)) << tests::utils::ErrorToStr(err);

    EXPECT_CALL(mRuntime0, StopInstance(static_cast<const InstanceIdent&>(startInstance), _))
        .WillOnce(Return(ErrorEnum::eNone));

    err = mLauncher.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, GetInstanceMonitoringData)
{
    const auto                cInstanceInfo = CreateInstanceInfo("item0", 0, "1.0.0", "runtime0");
    const Array<InstanceInfo> cStartInstances(&cInstanceInfo, 1);
    const auto                cMonitoringData = CreateMonitoringData(cInstanceInfo);

    auto err = mLauncher.Init(mAllocator, GetRuntimesArray(), mImageManager, mItemStatusProvider, mStatusHandler,
        mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection, mNetworkManager, mInstanceIDProvider,
        mResourceInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.GetInstancesStatuses(mReceivedStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_CALL(mRuntime0, StartInstance(cInstanceInfo, _))
        .WillOnce(Invoke([](const InstanceInfo& instance, InstanceStatus& status) {
            SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

            return ErrorEnum::eNone;
        }));

    err = UpdateInstances({}, cStartInstances);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mStatusHandler.WaitStatuses(mReceivedStatuses, cWaitTimeout);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_CALL(mRuntime0, GetInstanceMonitoringData(cInstanceInfo, _))
        .WillOnce(
            DoAll(SetArgReferee<1>(monitoring::InstanceMonitoringData(cMonitoringData)), Return(ErrorEnum::eNone)));

    auto instanceMonitoringData = std::make_unique<monitoring::InstanceMonitoringData>();

    err = mLauncher.GetInstanceMonitoringData(cInstanceInfo, *instanceMonitoringData);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_EQ(cMonitoringData, *instanceMonitoringData);

    err = mLauncher.GetInstanceMonitoringData(
        InstanceIdent {"unknown", "1.0.0", "", 999, UpdateItemTypeEnum::eService}, *instanceMonitoringData);
    EXPECT_TRUE(err.Is(ErrorEnum::eNotFound)) << tests::utils::ErrorToStr(err);

    EXPECT_CALL(mRuntime0, StopInstance(static_cast<const InstanceIdent&>(cInstanceInfo), _))
        .WillOnce(Return(ErrorEnum::eNone));

    err = mLauncher.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, GetRuntimesInfos)
{
    auto err = mLauncher.Init(mAllocator, GetRuntimesArray(), mImageManager, mItemStatusProvider, mStatusHandler,
        mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection, mNetworkManager, mInstanceIDProvider,
        mResourceInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_CALL(mRuntime0, GetRuntimeInfo)
        .WillOnce(DoAll(SetArgReferee<0>(CreateRuntimeInfo("runtime0")), Return(ErrorEnum::eNone)));
    EXPECT_CALL(mRuntime1, GetRuntimeInfo)
        .WillOnce(DoAll(SetArgReferee<0>(CreateRuntimeInfo("runtime1")), Return(ErrorEnum::eNone)));

    auto runtimeInfos = std::make_unique<StaticArray<RuntimeInfo, 2>>();

    err = mLauncher.GetRuntimesInfos(*runtimeInfos);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(runtimeInfos->Size(), GetRuntimesArray().Size());
    EXPECT_STREQ((*runtimeInfos)[0].mRuntimeID.CStr(), "runtime0");
    EXPECT_STREQ((*runtimeInfos)[1].mRuntimeID.CStr(), "runtime1");

    err = mLauncher.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, OnInstanceStatusChanged)
{
    const auto cInstanceInfo   = CreateInstanceInfo("item0", 0, "1.0.0", "runtime0");
    const auto cInstanceStatus = CreateInstanceStatus(cInstanceInfo, InstanceStateEnum::eActive);
    const auto cInactiveStatus = CreateInstanceStatus(cInstanceInfo, InstanceStateEnum::eInactive);

    mStorage.Init({cInstanceInfo});

    auto err = mLauncher.Init(mAllocator, GetRuntimesArray(), mImageManager, mItemStatusProvider, mStatusHandler,
        mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection, mNetworkManager, mInstanceIDProvider,
        mResourceInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.SubscribeListener(mStatusListener);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_CALL(mRuntime0, StartInstance).WillOnce(Invoke([](const InstanceInfo& instance, InstanceStatus& status) {
        SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

        return ErrorEnum::eNone;
    }));

    err = mLauncher.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    const auto stopStatuses = Array<InstanceStatus>(&cInactiveStatus, 1);

    EXPECT_CALL(mStatusListener, OnInstancesStatusesChanged(stopStatuses)).Times(1);

    EXPECT_CALL(mRuntime0, StopInstance(static_cast<const InstanceIdent&>(cInstanceInfo), _))
        .WillOnce(Invoke([this](const InstanceIdent& instance, InstanceStatus& status) {
            SetInstanceStatus(instance, InstanceStateEnum::eInactive, status);

            mLauncher.OnInstancesStatusesReceived(Array<InstanceStatus>(&status, 1));

            return ErrorEnum::eNone;
        }));

    err = mLauncher.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.UnsubscribeListener(mStatusListener);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.UnsubscribeListener(mStatusListener);
    ASSERT_TRUE(err.Is(ErrorEnum::eNotFound)) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, RebootRuntimeOnStartInstance)
{
    const auto cInstanceInfo   = CreateInstanceInfo("item0", 0, "1.0.0", "runtime0");
    const auto cInstanceStatus = CreateInstanceStatus(cInstanceInfo, InstanceStateEnum::eActive);

    mStorage.Init({cInstanceInfo});

    auto err = mLauncher.Init(mAllocator, GetRuntimesArray(), mImageManager, mItemStatusProvider, mStatusHandler,
        mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection, mNetworkManager, mInstanceIDProvider,
        mResourceInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_CALL(mRuntime0, StartInstance).WillOnce(Invoke([&](const InstanceInfo& instance, InstanceStatus& status) {
        SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

        auto err = mLauncher.RebootRequired("runtime0");
        EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

        return ErrorEnum::eNone;
    }));

    std::promise<void> rebootPromise;

    EXPECT_CALL(mRuntime0, Reboot()).WillOnce(Invoke([&](void) {
        rebootPromise.set_value();

        return ErrorEnum::eNone;
    }));

    err = mLauncher.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.GetInstancesStatuses(mReceivedStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), 1);

    EXPECT_EQ(mReceivedStatuses[0], cInstanceStatus);

    const auto statuses = Array<InstanceStatus>(&cInstanceStatus, 1);

    mLauncher.OnInstancesStatusesReceived(statuses);

    err = mStatusHandler.WaitStatuses(mReceivedStatuses, cWaitTimeout);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), 1);
    EXPECT_EQ(mReceivedStatuses[0], cInstanceStatus);

    EXPECT_TRUE(rebootPromise.get_future().wait_for(std::chrono::milliseconds(cWaitTimeout.Milliseconds()))
        == std::future_status::ready);

    EXPECT_CALL(mRuntime0, StopInstance(static_cast<const InstanceIdent&>(cInstanceInfo), _))
        .WillOnce(Return(ErrorEnum::eNone));

    err = mLauncher.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, RebootRuntime)
{
    auto err = mLauncher.Init(mAllocator, GetRuntimesArray(), mImageManager, mItemStatusProvider, mStatusHandler,
        mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection, mNetworkManager, mInstanceIDProvider,
        mResourceInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.SubscribeListener(mStatusListener);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    std::promise<void> rebootPromise;

    EXPECT_CALL(mRuntime0, Reboot()).WillOnce(Invoke([&](void) {
        rebootPromise.set_value();
        return ErrorEnum::eNone;
    }));

    err = mLauncher.Start();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.GetInstancesStatuses(mReceivedStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.RebootRequired("runtime0");
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.RebootRequired("unknown_runtime");
    ASSERT_TRUE(err.Is(ErrorEnum::eNone)) << tests::utils::ErrorToStr(err);

    EXPECT_TRUE(rebootPromise.get_future().wait_for(std::chrono::milliseconds(cWaitTimeout.Milliseconds()))
        == std::future_status::ready);

    err = mLauncher.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.UnsubscribeListener(mStatusListener);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, OnInstancesStatusesReceived)
{
    auto err = mLauncher.Init(mAllocator, GetRuntimesArray(), mImageManager, mItemStatusProvider, mStatusHandler,
        mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection, mNetworkManager, mInstanceIDProvider,
        mResourceInfoProvider);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.SubscribeListener(mStatusListener);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    std::promise<void> notifyPromise;

    EXPECT_CALL(mStatusListener, OnInstancesStatusesChanged).WillOnce(Invoke([&](const Array<InstanceStatus>&) {
        auto params = std::make_unique<InstanceMonitoringParams>();

        mLauncher.GetInstanceMonitoringParams({}, *params);

        notifyPromise.set_value();
    }));

    err = mLauncher.OnInstancesStatusesReceived({});
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_TRUE(notifyPromise.get_future().wait_for(std::chrono::milliseconds(cWaitTimeout.Milliseconds()))
        == std::future_status::ready);
}

TEST_F(LauncherTest, OnInstancesStatusesReceivedKeepsRuntimeState)
{
    const std::vector cStoredInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
        CreateInstanceInfo("item1", 1, "1.0.0", "runtime0"),
    };

    mStorage.Init(cStoredInfos);

    ExpectInstanceIDs();
    ExpectStartStopInstances();

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    mStatusHandler.ClearStatuses();

    // The runtime reports that the instance crashed.
    const std::vector cRuntimeStatuses = {
        CreateInstanceStatus(cStoredInfos[0], InstanceStateEnum::eFailed),
    };

    auto err = mLauncher.OnInstancesStatusesReceived(
        Array<InstanceStatus>(cRuntimeStatuses.data(), cRuntimeStatuses.size()));
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mStatusHandler.WaitStatuses(mReceivedStatuses, cWaitTimeout);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), 1);
    EXPECT_EQ(mReceivedStatuses[0].mState, InstanceStateEnum::eFailed);

    // The node instances statuses keep the state reported by the runtime.
    err = mLauncher.GetInstancesStatuses(mReceivedStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), cStoredInfos.size());

    for (const auto& [info, state] : std::vector<std::pair<InstanceInfo, InstanceStateEnum>> {
             {cStoredInfos[0], InstanceStateEnum::eFailed},
             {cStoredInfos[1], InstanceStateEnum::eActive},
         }) {
        const auto* status = FindStatus(info);
        ASSERT_NE(status, nullptr) << info;

        EXPECT_EQ(status->mState, state) << info;
    }

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, InitFailsOnTooManyRuntimes)
{
    std::vector<std::unique_ptr<StrictMock<RuntimeMock>>> runtimeMocks;
    std::vector<RuntimeItf*>                              runtimes;

    for (size_t i = 0; i <= cMaxNumNodeRuntimes; ++i) {
        runtimeMocks.push_back(std::make_unique<StrictMock<RuntimeMock>>());
        runtimes.push_back(runtimeMocks.back().get());
    }

    auto err = mLauncher.Init(mAllocator, Array<RuntimeItf*>(runtimes.data(), runtimes.size()), mImageManager,
        mItemStatusProvider, mStatusHandler, mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection,
        mNetworkManager, mInstanceIDProvider, mResourceInfoProvider);
    EXPECT_TRUE(err.Is(ErrorEnum::eNoMemory)) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, StartFailsOnRuntimeStartError)
{
    auto err = InitLauncher();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_CALL(mRuntime0, Start).WillOnce(Return(ErrorEnum::eFailed));

    err = mLauncher.Start();
    EXPECT_TRUE(err.Is(ErrorEnum::eFailed)) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, StartFailsOnGetRuntimeInfoError)
{
    auto err = InitLauncher();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_CALL(mRuntime1, GetRuntimeInfo).WillOnce(Return(ErrorEnum::eFailed));

    err = mLauncher.Start();
    EXPECT_TRUE(err.Is(ErrorEnum::eFailed)) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, StartFailsOnGetStoredInstancesError)
{
    mStorage.SetGetAllError(ErrorEnum::eFailed);

    auto err = InitLauncher();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.Start();
    EXPECT_TRUE(err.Is(ErrorEnum::eFailed)) << tests::utils::ErrorToStr(err);

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, StartFailsOnStoredInstancesAllocationError)
{
    auto err = InitLauncher();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    mAllocator.Fail(TestAllocator::cAnySize);

    err = mLauncher.Start();
    EXPECT_TRUE(err.Is(ErrorEnum::eNoMemory)) << tests::utils::ErrorToStr(err);
    EXPECT_EQ(mAllocator.NumFailed(), 1);

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, StartFailsOnRuntimeInstancesAllocationError)
{
    auto err = InitLauncher();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    // The first allocation is the stored instances, the second one is the instances of the first runtime.
    mAllocator.Fail(TestAllocator::cAnySize, 1);

    EXPECT_CALL(mRuntime0, InitInstances).Times(0);

    err = mLauncher.Start();
    EXPECT_TRUE(err.Is(ErrorEnum::eNoMemory)) << tests::utils::ErrorToStr(err);
    EXPECT_EQ(mAllocator.NumFailed(), 1);

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, StartFailsOnSubscribeListenerError)
{
    EXPECT_CALL(mCloudConnection, SubscribeListener).WillOnce(Return(ErrorEnum::eFailed));

    auto err = InitLauncher();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.Start();
    EXPECT_TRUE(err.Is(ErrorEnum::eFailed)) << tests::utils::ErrorToStr(err);

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, StartIgnoresRuntimeInitInstancesError)
{
    const std::vector cStoredInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
    };

    mStorage.Init(cStoredInfos);

    ExpectStartStopInstances();

    EXPECT_CALL(mRuntime0, InitInstances).WillOnce(Return(ErrorEnum::eFailed));

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    ASSERT_EQ(mReceivedStatuses.Size(), 1);
    EXPECT_EQ(mReceivedStatuses[0].mState, InstanceStateEnum::eActive);

    auto err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, StartSkipsStoredInstanceWithoutInstanceID)
{
    const std::vector cStoredInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
    };

    mStorage.Init(cStoredInfos);

    EXPECT_CALL(mInstanceIDProvider, GetInstanceID).WillRepeatedly(Return(ErrorEnum::eFailed));
    EXPECT_CALL(mRuntime0, StartInstance).Times(0);

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    EXPECT_TRUE(mReceivedStatuses.IsEmpty());

    auto err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, StopReturnsFirstError)
{
    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    EXPECT_CALL(mCloudConnection, UnsubscribeListener).WillOnce(Return(ErrorEnum::eFailed));
    EXPECT_CALL(mImageManager, Cancel).WillOnce(Return(ErrorEnum::eWrongState));
    EXPECT_CALL(mRuntime1, Stop).WillOnce(Return(ErrorEnum::eWrongState));

    auto err = mLauncher.Stop();
    EXPECT_TRUE(err.Is(ErrorEnum::eFailed)) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, StopReturnsRuntimeStopError)
{
    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    EXPECT_CALL(mRuntime0, Stop).WillOnce(Return(ErrorEnum::eWrongState));
    EXPECT_CALL(mRuntime1, Stop).WillOnce(Return(ErrorEnum::eFailed));

    auto err = mLauncher.Stop();
    EXPECT_TRUE(err.Is(ErrorEnum::eWrongState)) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, UpdateInstancesFailsOnAllocationError)
{
    const std::vector cStartInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
    };
    const Array<InstanceInfo> cStartInstances(cStartInfos.data(), cStartInfos.size());

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    // The first allocation is the stop list, the second one is the start list.
    for (size_t skip = 0; skip < 2; ++skip) {
        mAllocator.Fail(TestAllocator::cAnySize, skip);

        auto err = UpdateInstances({}, cStartInstances);
        EXPECT_TRUE(err.Is(ErrorEnum::eNoMemory)) << tests::utils::ErrorToStr(err);
        EXPECT_EQ(mAllocator.NumFailed(), 1);
    }

    // The launch is finished on error, so the next request is processed.
    ExpectStartStopInstances();

    auto err = RunUpdate({}, cStartInfos);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), 1);
    EXPECT_EQ(mReceivedStatuses[0].mState, InstanceStateEnum::eActive);

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, UpdateInstancesSkipsLaunchOnBufferAllocationError)
{
    const std::vector cStartInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
    };

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    EXPECT_CALL(mImageManager, InstallItem).Times(0);
    EXPECT_CALL(mRuntime0, StartInstance).Times(0);

    // The allocations after the stop and start lists are: remove items, install items, repaired items and processed
    // instances.
    for (size_t skip = 2; skip < 6; ++skip) {
        mAllocator.Fail(TestAllocator::cAnySize, skip);

        auto err = RunUpdate({}, cStartInfos);
        ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

        EXPECT_EQ(mAllocator.NumFailed(), 1) << "skip: " << skip;
        EXPECT_TRUE(mReceivedStatuses.IsEmpty()) << "skip: " << skip;
    }

    auto err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, NodeStatusesAreNotSentOnAllocationError)
{
    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    mAllocator.Fail(sizeof(InstanceStatusArray));

    auto err = UpdateInstances({}, {});
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.GetInstancesStatuses(mReceivedStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_EQ(mAllocator.NumFailed(), 1);

    err = mStatusHandler.WaitStatuses(mReceivedStatuses, 0);
    EXPECT_TRUE(err.Is(ErrorEnum::eTimeout)) << tests::utils::ErrorToStr(err);

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, OnInstancesStatusesReceivedReturnsSendError)
{
    const auto cStatus
        = CreateInstanceStatus(CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"), InstanceStateEnum::eActive);

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    mStatusHandler.SetError(ErrorEnum::eFailed);

    auto err = mLauncher.OnInstancesStatusesReceived(Array<InstanceStatus>(&cStatus, 1));
    EXPECT_TRUE(err.Is(ErrorEnum::eFailed)) << tests::utils::ErrorToStr(err);

    mStatusHandler.SetError(ErrorEnum::eNone);

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, OnInstancesStatusesReceivedSkipsKnownPersistentComponent)
{
    auto cComponentInfo = CreateInstanceInfo("item0", 0, "1.0.0", "runtime0", UpdateItemTypeEnum::eComponent);

    cComponentInfo.mPersistent = true;

    const auto cStatus
        = CreateInstanceStatus(cComponentInfo, InstanceStateEnum::eActive, UpdateItemTypeEnum::eComponent, true);

    mStorage.Init({cComponentInfo});

    ExpectStartStopInstances();

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    auto err = mLauncher.OnInstancesStatusesReceived(Array<InstanceStatus>(&cStatus, 1));
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    auto storedInstances = std::make_unique<InstanceInfoArray>();

    err = mStorage.GetAllInstancesInfos(*storedInstances);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_EQ(storedInstances->Size(), 1);
    EXPECT_EQ((*storedInstances)[0], cComponentInfo);

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, OnInstancesStatusesReceivedFailsToStorePersistentComponent)
{
    const auto cStatus = CreateInstanceStatus(CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
        InstanceStateEnum::eActive, UpdateItemTypeEnum::eComponent, true);

    auto err = InitLauncher();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    mAllocator.Fail(sizeof(InstanceInfo));

    err = mLauncher.OnInstancesStatusesReceived(Array<InstanceStatus>(&cStatus, 1));
    EXPECT_TRUE(err.Is(ErrorEnum::eNoMemory)) << tests::utils::ErrorToStr(err);
    EXPECT_EQ(mAllocator.NumFailed(), 1);

    mStorage.SetUpdateError(ErrorEnum::eFailed);

    err = mLauncher.OnInstancesStatusesReceived(Array<InstanceStatus>(&cStatus, 1));
    EXPECT_TRUE(err.Is(ErrorEnum::eFailed)) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, RebootRequiredQueue)
{
    auto err = InitLauncher();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.RebootRequired("runtime0");
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.RebootRequired("runtime0");
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    for (size_t i = 1; i < cMaxNumNodeRuntimes; ++i) {
        err = mLauncher.RebootRequired(String(("runtime" + std::to_string(i)).c_str()));
        EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
    }

    err = mLauncher.RebootRequired("runtimeX");
    EXPECT_TRUE(err.Is(ErrorEnum::eNoMemory)) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, RebootRuntimeFailed)
{
    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    std::promise<void> rebootPromise;

    EXPECT_CALL(mRuntime1, Reboot()).WillOnce(Invoke([&]() {
        rebootPromise.set_value();

        return ErrorEnum::eFailed;
    }));

    auto err = mLauncher.RebootRequired("runtime1");
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_TRUE(rebootPromise.get_future().wait_for(std::chrono::milliseconds(cWaitTimeout.Milliseconds()))
        == std::future_status::ready);

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, GetInfoErrors)
{
    const std::vector cStoredInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
        CreateInstanceInfo("item1", 1, "1.0.0", "runtime1"),
    };

    mStorage.Init(cStoredInfos);

    ExpectStartStopInstances();

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    auto statuses = std::make_unique<StaticArray<InstanceStatus, 1>>();

    auto err = mLauncher.GetInstancesStatuses(*statuses);
    EXPECT_TRUE(err.Is(ErrorEnum::eNoMemory)) << tests::utils::ErrorToStr(err);

    auto params = std::make_unique<InstanceMonitoringParams>();

    err = mLauncher.GetInstanceMonitoringParams(cStoredInfos[0], *params);
    EXPECT_TRUE(err.Is(ErrorEnum::eNotSupported)) << tests::utils::ErrorToStr(err);

    auto monitoringData = std::make_unique<monitoring::InstanceMonitoringData>();

    EXPECT_CALL(mRuntime0, GetInstanceMonitoringData).WillOnce(Return(ErrorEnum::eFailed));

    err = mLauncher.GetInstanceMonitoringData(cStoredInfos[0], *monitoringData);
    EXPECT_TRUE(err.Is(ErrorEnum::eFailed)) << tests::utils::ErrorToStr(err);

    auto runtimes = std::make_unique<StaticArray<RuntimeInfo, 1>>();

    err = mLauncher.GetRuntimesInfos(*runtimes);
    EXPECT_TRUE(err.Is(ErrorEnum::eNoMemory)) << tests::utils::ErrorToStr(err);

    auto allRuntimes = std::make_unique<StaticArray<RuntimeInfo, cMaxNumNodeRuntimes>>();

    EXPECT_CALL(mRuntime0, GetRuntimeInfo).WillOnce(Return(ErrorEnum::eFailed));

    err = mLauncher.GetRuntimesInfos(*allRuntimes);
    EXPECT_TRUE(err.Is(ErrorEnum::eFailed)) << tests::utils::ErrorToStr(err);

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, SubscribeListenerErrors)
{
    std::array<instancestatusprovider::ListenerMock, 4> listeners;

    auto err = InitLauncher();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.SubscribeListener(mStatusListener);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.SubscribeListener(mStatusListener);
    EXPECT_TRUE(err.Is(ErrorEnum::eAlreadyExist)) << tests::utils::ErrorToStr(err);

    for (auto& listener : listeners) {
        err = mLauncher.SubscribeListener(listener);
        if (!err.IsNone()) {
            break;
        }
    }

    EXPECT_TRUE(err.Is(ErrorEnum::eNoMemory)) << tests::utils::ErrorToStr(err);

    for (auto& listener : listeners) {
        (void)mLauncher.UnsubscribeListener(listener);
    }

    err = mLauncher.UnsubscribeListener(mStatusListener);
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, CloudReconnectKeepsInstancesRunning)
{
    const std::vector cStoredInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
    };

    mStorage.Init(cStoredInfos);

    EXPECT_CALL(mRuntime0, StartInstance).WillOnce(Invoke([](const InstanceInfo& instance, InstanceStatus& status) {
        SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

        return ErrorEnum::eNone;
    }));

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_NE(mCloudConnectionListener, nullptr);

    mCloudConnectionListener->OnDisconnect();
    mCloudConnectionListener->OnConnect();

    auto err = mLauncher.GetInstancesStatuses(mReceivedStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), 1);
    EXPECT_EQ(mReceivedStatuses[0].mState, InstanceStateEnum::eActive);

    EXPECT_CALL(mRuntime0, StopInstance).WillOnce(Return(ErrorEnum::eNone));

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, UpdateInstancesStopErrors)
{
    const std::vector cStoredInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
        CreateInstanceInfo("item0", 1, "1.0.0", "runtime0"),
        CreateInstanceInfo("item1", 2, "1.0.0", "runtime1", UpdateItemTypeEnum::eComponent),
    };
    const InstanceIdent cUnknownInstance = CreateInstanceInfo("item9", 9, "1.0.0", "runtime0");

    mStorage.Init(cStoredInfos);

    ExpectInstanceIDs();
    ExpectStartStopInstances();

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_EQ(mReceivedStatuses.Size(), cStoredInfos.size());

    EXPECT_CALL(mRuntime0, StopInstance(static_cast<const InstanceIdent&>(cStoredInfos[0]), _))
        .WillOnce(Return(ErrorEnum::eFailed));
    EXPECT_CALL(mNetworkManager, StopInstanceNetwork(String("item0_1"), _)).WillOnce(Return(ErrorEnum::eFailed));
    EXPECT_CALL(mImageManager, RemoveItem).WillRepeatedly(Return(ErrorEnum::eNone));
    EXPECT_CALL(mImageManager, RemoveItem(String("item0"), String("1.0.0"))).WillOnce(Return(ErrorEnum::eFailed));

    mStorage.SetRemoveError(ErrorEnum::eFailed);

    auto err = RunUpdate({cStoredInfos[0], cStoredInfos[1], cUnknownInstance}, {});
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), 1);
    EXPECT_EQ(static_cast<const InstanceIdent&>(mReceivedStatuses[0]), cStoredInfos[2]);

    mStorage.SetRemoveError(ErrorEnum::eNone);

    EXPECT_CALL(mNetworkManager, StopInstanceNetwork).Times(0);
    EXPECT_CALL(mNetworkManager, ReleaseInstanceNetwork(String("item1_2"), _)).WillOnce(Return(ErrorEnum::eFailed));

    err = RunUpdate({cStoredInfos[2]}, {});
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_TRUE(mReceivedStatuses.IsEmpty());

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, UpdateInstancesStartErrors)
{
    const std::vector cStartInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "unknown"),
        CreateInstanceInfo("item1", 1, "1.0.0", "runtime0"),
        CreateInstanceInfo("item2", 2, "1.0.0", "runtime0"),
        CreateInstanceInfo("item3", 3, "1.0.0", "runtime1", UpdateItemTypeEnum::eComponent),
        CreateInstanceInfo("item4", 4, "1.0.0", "runtime1"),
        CreateInstanceInfo("item5", 5, "1.0.0", "unknown"),
    };

    ExpectStartStopInstances();

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    EXPECT_CALL(mInstanceIDProvider, GetInstanceID)
        .WillRepeatedly(Invoke([](const InstanceIdent& instance, String& instanceID) -> Error {
            if (instance.mItemID == "item1") {
                return ErrorEnum::eFailed;
            }

            return GetTestInstanceID(instance, instanceID);
        }));
    // The failed instances are kept in the desired set, so they are processed again by the next request.
    EXPECT_CALL(mNetworkManager, StartInstanceNetwork(String("item2_2"), _)).WillRepeatedly(Return(ErrorEnum::eFailed));
    EXPECT_CALL(mNetworkManager, CreateInstanceNetwork(String("item4_4"), _, _))
        .WillRepeatedly(Return(ErrorEnum::eFailed));

    auto err = RunUpdate({}, cStartInfos);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), cStartInfos.size() - 1);
    EXPECT_EQ(FindStatus(cStartInfos[1]), nullptr);

    for (const auto& [index, state, error] : std::vector<std::tuple<size_t, InstanceStateEnum, ErrorEnum>> {
             {0, InstanceStateEnum::eFailed, ErrorEnum::eNotFound},
             {2, InstanceStateEnum::eFailed, ErrorEnum::eFailed},
             {3, InstanceStateEnum::eActive, ErrorEnum::eNone},
             {4, InstanceStateEnum::eFailed, ErrorEnum::eFailed},
             {5, InstanceStateEnum::eFailed, ErrorEnum::eNotFound},
         }) {
        const auto* status = FindStatus(cStartInfos[index]);
        ASSERT_NE(status, nullptr) << "index: " << index;

        EXPECT_EQ(status->mState, state) << "index: " << index;
        EXPECT_TRUE(status->mError.Is(error)) << "index: " << index << tests::utils::ErrorToStr(status->mError);
    }

    auto monitoringData = std::make_unique<monitoring::InstanceMonitoringData>();

    err = mLauncher.GetInstanceMonitoringData(cStartInfos[5], *monitoringData);
    EXPECT_TRUE(err.Is(ErrorEnum::eNotFound)) << tests::utils::ErrorToStr(err);

    err = RunUpdate({cStartInfos[0]}, {});
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_EQ(FindStatus(cStartInfos[0]), nullptr);

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, PrepareInstanceErrors)
{
    auto manifestWithoutItemConfig = std::make_unique<oci::ImageManifest>();

    ExpectStartStopInstances();

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    const std::vector<std::pair<std::function<void()>, ErrorEnum>> cTestCases = {
        {[&]() { mStorage.SetUpdateError(ErrorEnum::eFailed); }, ErrorEnum::eFailed},
        {[&]() {
             EXPECT_CALL(mItemInfoProvider, GetBlobPath).WillOnce(Return(ErrorEnum::eFailed)).RetiresOnSaturation();
         },
            ErrorEnum::eFailed},
        {[&]() { EXPECT_CALL(mOCISpec, LoadImageManifest).WillOnce(Return(ErrorEnum::eFailed)).RetiresOnSaturation(); },
            ErrorEnum::eFailed},
        {[&]() {
             EXPECT_CALL(mOCISpec, LoadImageManifest)
                 .WillOnce(DoAll(SetArgReferee<1>(*manifestWithoutItemConfig), Return(ErrorEnum::eNone)))
                 .RetiresOnSaturation();
         },
            ErrorEnum::eNotFound},
        {[&]() {
             EXPECT_CALL(mItemInfoProvider, GetBlobPath)
                 .WillOnce(Return(ErrorEnum::eNone))
                 .WillOnce(Return(ErrorEnum::eFailed))
                 .RetiresOnSaturation();
         },
            ErrorEnum::eFailed},
        {[&]() {
             EXPECT_CALL(mItemInfoProvider, GetBlobPath)
                 .WillOnce(Return(ErrorEnum::eNone))
                 .WillOnce(Return(ErrorEnum::eNone))
                 .WillOnce(Return(ErrorEnum::eFailed))
                 .RetiresOnSaturation();
         },
            ErrorEnum::eFailed},
        {[&]() { EXPECT_CALL(mOCISpec, LoadImageConfig).WillOnce(Return(ErrorEnum::eFailed)).RetiresOnSaturation(); },
            ErrorEnum::eFailed},
    };

    for (size_t i = 0; i < cTestCases.size(); ++i) {
        const auto cInstance = CreateInstanceInfo(String(("item" + std::to_string(i)).c_str()), i, "1.0.0", "runtime0");

        cTestCases[i].first();

        auto err = RunOnly({cInstance});
        ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

        mStorage.SetUpdateError(ErrorEnum::eNone);

        const auto* status = FindStatus(cInstance);
        ASSERT_NE(status, nullptr) << "case: " << i;

        EXPECT_EQ(status->mState, InstanceStateEnum::eFailed) << "case: " << i;
        EXPECT_TRUE(status->mError.Is(cTestCases[i].second))
            << "case: " << i << " " << tests::utils::ErrorToStr(status->mError);
    }

    auto err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, CreateInstanceNetworkConfig)
{
    const auto cInstance  = CreateInstanceInfo("item0", 0, "1.0.0", "runtime0");
    const auto cInstance1 = CreateInstanceInfo("item1", 1, "1.0.0", "runtime0");
    auto       itemConfig = std::make_unique<oci::ItemConfig>();

    itemConfig->mResources.EmplaceBack();
    itemConfig->mResources.Back().mName = "resource0";
    itemConfig->mHostname.EmplaceValue();
    *itemConfig->mHostname = "hostname0";
    itemConfig->mQuotas.mDownloadSpeed.SetValue(1);
    itemConfig->mQuotas.mUploadSpeed.SetValue(2);
    itemConfig->mQuotas.mDownloadLimit.SetValue(3);
    itemConfig->mQuotas.mUploadLimit.SetValue(4);

    EXPECT_CALL(mOCISpec, LoadItemConfig)
        .WillRepeatedly(DoAll(SetArgReferee<1>(*itemConfig), Return(ErrorEnum::eNone)));

    ExpectInstanceIDs();
    ExpectStartStopInstances();

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    EXPECT_CALL(mResourceInfoProvider, GetResourceInfo(String("resource0"), _))
        .WillOnce(Invoke([](const String&, resourcemanager::ResourceInfo& info) {
            return info.mHosts.PushBack(Host("10.0.0.1", "host0"));
        }));
    EXPECT_CALL(mNetworkManager, CreateInstanceNetwork(String("item0_0"), _, _))
        .WillOnce(Invoke([](const String&, const String&, const networkmanager::InstanceNetworkConfig& config) {
            EXPECT_EQ(config.mHostname, "hostname0");
            EXPECT_EQ(config.mIngressKbit, 1U);
            EXPECT_EQ(config.mEgressKbit, 2U);
            EXPECT_EQ(config.mDownloadLimit, 3U);
            EXPECT_EQ(config.mUploadLimit, 4U);
            EXPECT_EQ(config.mHosts.Size(), 1);

            return ErrorEnum::eNone;
        }));

    auto err = RunUpdate({}, {cInstance});
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), 1);
    EXPECT_EQ(mReceivedStatuses[0].mState, InstanceStateEnum::eActive);

    EXPECT_CALL(mResourceInfoProvider, GetResourceInfo).WillOnce(Return(ErrorEnum::eNotFound));

    err = RunUpdate({}, {cInstance1});
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    const auto* status = FindStatus(cInstance1);
    ASSERT_NE(status, nullptr);
    EXPECT_EQ(status->mState, InstanceStateEnum::eFailed);
    EXPECT_TRUE(status->mError.Is(ErrorEnum::eNotFound)) << tests::utils::ErrorToStr(status->mError);

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, NetworkBatchBeginError)
{
    const auto cInstance = CreateInstanceInfo("item0", 0, "1.0.0", "runtime0");

    ExpectStartStopInstances();

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    EXPECT_CALL(mNetworkManager, BeginBatch()).WillRepeatedly(Return(ErrorEnum::eFailed));
    EXPECT_CALL(mNetworkManager, FlushBatch(_)).Times(0);

    auto err = RunUpdate({}, {cInstance});
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), 1);
    EXPECT_EQ(mReceivedStatuses[0].mState, InstanceStateEnum::eActive);

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, NetworkBatchFlushError)
{
    const auto cInstance = CreateInstanceInfo("item0", 0, "1.0.0", "runtime0");

    ExpectInstanceIDs();
    ExpectStartStopInstances();

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    EXPECT_CALL(mNetworkManager, FlushBatch(_))
        .WillRepeatedly(DoAll(WithArg<0>([](auto& failedInstanceIDs) {
            failedInstanceIDs.PushBack("unknown");
            failedInstanceIDs.PushBack("item0_0");
        }),
            Return(ErrorEnum::eFailed)));
    EXPECT_CALL(mNetworkManager, StopInstanceNetwork(String("item0_0"), _))
        .Times(AtLeast(1))
        .WillRepeatedly(Return(ErrorEnum::eFailed));
    EXPECT_CALL(mRuntime0, StartInstance).Times(0);

    auto err = RunUpdate({}, {cInstance});
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), 1);
    EXPECT_EQ(mReceivedStatuses[0].mState, InstanceStateEnum::eFailed);
    EXPECT_TRUE(mReceivedStatuses[0].mError.Is(ErrorEnum::eFailed))
        << tests::utils::ErrorToStr(mReceivedStatuses[0].mError);

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, UpdateInstancesStopsInstanceWithModifiedParamsOnce)
{
    const auto cStoredInfo   = CreateInstanceInfo("item0", 0, "1.0.0", "runtime0");
    const auto cModifiedInfo = CreateInstanceInfo("item0", 0, "2.0.0", "runtime0");

    mStorage.Init({cStoredInfo});

    ExpectStartStopInstances();

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    EXPECT_CALL(mRuntime0, StopInstance(static_cast<const InstanceIdent&>(cStoredInfo), _))
        .WillOnce(Return(ErrorEnum::eNone));

    auto err = RunUpdate({cStoredInfo}, {cModifiedInfo});
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), 1);
    EXPECT_EQ(mReceivedStatuses[0].mState, InstanceStateEnum::eActive);
    EXPECT_EQ(mReceivedStatuses[0].mVersion, "2.0.0");

    EXPECT_CALL(mRuntime0, StopInstance).WillOnce(Return(ErrorEnum::eNone));

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, OfflineTTLStopFailure)
{
    const std::vector cStoredInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
        CreateInstanceInfo("item1", 1, "1.0.0", "runtime1"),
    };

    mItemConfig.mOfflineTTL = Time::cMilliseconds;
    EXPECT_CALL(mOCISpec, LoadItemConfig)
        .WillRepeatedly(DoAll(SetArgReferee<1>(mItemConfig), Return(ErrorEnum::eNone)));

    mStorage.Init(cStoredInfos);

    EXPECT_CALL(mRuntime0, StartInstance).WillOnce(Invoke([](const InstanceInfo& instance, InstanceStatus& status) {
        SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

        return ErrorEnum::eNone;
    }));
    EXPECT_CALL(mRuntime1, StartInstance).WillOnce(Return(ErrorEnum::eFailed));

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    ASSERT_EQ(mReceivedStatuses.Size(), cStoredInfos.size());

    std::promise<void> stopPromise;

    EXPECT_CALL(mRuntime1, StopInstance).Times(0);
    EXPECT_CALL(mRuntime0, StopInstance(static_cast<const InstanceIdent&>(cStoredInfos[0]), _))
        .WillOnce(Invoke([&](const InstanceIdent& instance, InstanceStatus& status) {
            SetInstanceStatus(instance, InstanceStateEnum::eFailed, status);

            stopPromise.set_value();

            return ErrorEnum::eFailed;
        }));

    mCloudConnectionListener->OnDisconnect();

    ASSERT_TRUE(stopPromise.get_future().wait_for(std::chrono::seconds(5)) == std::future_status::ready)
        << "Runtime0 StopInstance was not called";

    EXPECT_CALL(mRuntime0, StopInstance).WillRepeatedly(Return(ErrorEnum::eNone));
    EXPECT_CALL(mRuntime1, StopInstance).WillRepeatedly(Return(ErrorEnum::eNone));

    auto err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, ModuleStartFailsInstanceOnConfigsAllocationError)
{
    const std::vector cStoredInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
    };

    mStorage.Init(cStoredInfos);

    ExpectStartStopInstances();

    // The configs of the stored instance are loaded by its start: the instance whose configs can't be loaded isn't
    // started and fails without the recovery.
    EXPECT_CALL(mRuntime0, StartInstance).Times(0);
    EXPECT_CALL(mImageManager, InstallItem).Times(0);

    for (const auto size : {sizeof(oci::ItemConfig), sizeof(oci::ImageConfig)}) {
        auto launcher = std::make_unique<Launcher>();

        auto err = launcher->Init(mAllocator, GetRuntimesArray(), mImageManager, mItemStatusProvider, mStatusHandler,
            mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection, mNetworkManager,
            mInstanceIDProvider, mResourceInfoProvider);
        ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

        mAllocator.Fail(size);

        err = launcher->Start();
        ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

        err = launcher->GetInstancesStatuses(mReceivedStatuses);
        ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

        EXPECT_EQ(mAllocator.NumFailed(), 1) << "size: " << size;

        ASSERT_EQ(mReceivedStatuses.Size(), 1);
        EXPECT_EQ(mReceivedStatuses[0].mState, InstanceStateEnum::eFailed) << "size: " << size;
        EXPECT_TRUE(mReceivedStatuses[0].mError.Is(ErrorEnum::eNoMemory))
            << "size: " << size << " " << tests::utils::ErrorToStr(mReceivedStatuses[0].mError);

        err = launcher->Stop();
        EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
    }
}

TEST_F(LauncherTest, ItemsAreNotInstalledOnItemsStatusesAllocationError)
{
    const auto cInstance = CreateInstanceInfo("item0", 0, "1.0.0", "runtime0");

    ExpectStartStopInstances();

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    // The installed items can't be got, so no item is installed and the instance is prepared from the stored content.
    EXPECT_CALL(mItemStatusProvider, GetItemsStatuses).Times(0);
    EXPECT_CALL(mImageManager, InstallItem).Times(0);

    mAllocator.Fail(sizeof(StaticArray<UpdateItemStatus, cMaxNumUpdateItems * 2>));

    auto err = RunUpdate({}, {cInstance});
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_EQ(mAllocator.NumFailed(), 1);

    ASSERT_EQ(mReceivedStatuses.Size(), 1);
    EXPECT_EQ(mReceivedStatuses[0].mState, InstanceStateEnum::eActive) << mReceivedStatuses[0];

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, PrepareInstanceFailsOnAllocationError)
{
    // Prepare configs, load configs buffers and network config buffers.
    const std::vector<size_t> cSizes = {
        sizeof(oci::ItemConfig),
        sizeof(oci::ImageConfig),
        sizeof(StaticString<cFilePathLen>),
        sizeof(oci::ImageManifest),
        sizeof(networkmanager::InstanceNetworkConfig),
        sizeof(resourcemanager::ResourceInfo),
    };

    ExpectStartStopInstances();

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    for (size_t i = 0; i < cSizes.size(); ++i) {
        const auto cInstance = CreateInstanceInfo(String(("item" + std::to_string(i)).c_str()), i, "1.0.0", "runtime0");

        mAllocator.Fail(cSizes[i]);

        auto err = RunOnly({cInstance});
        ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

        EXPECT_EQ(mAllocator.NumFailed(), 1) << "case: " << i;

        const auto* status = FindStatus(cInstance);
        ASSERT_NE(status, nullptr) << "case: " << i;

        EXPECT_EQ(status->mState, InstanceStateEnum::eFailed) << "case: " << i;
        EXPECT_TRUE(status->mError.Is(ErrorEnum::eNoMemory))
            << "case: " << i << " " << tests::utils::ErrorToStr(status->mError);
    }

    auto err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, NetworkBatchSkippedOnAllocationError)
{
    using FailedIDs = StaticArray<StaticString<cIDLen>, cMaxNumInstances>;

    const auto cInstance = CreateInstanceInfo("item0", 0, "1.0.0", "runtime0");

    ExpectStartStopInstances();

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    EXPECT_CALL(mNetworkManager, FlushBatch(_)).Times(0);

    mAllocator.Fail(sizeof(FailedIDs), 0, 2);

    auto err = RunUpdate({}, {cInstance});
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_EQ(mAllocator.NumFailed(), 2);

    ASSERT_EQ(mReceivedStatuses.Size(), 1);
    EXPECT_EQ(mReceivedStatuses[0].mState, InstanceStateEnum::eActive);

    mAllocator.Fail(sizeof(FailedIDs));

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_EQ(mAllocator.NumFailed(), 1);
}

TEST_F(LauncherTest, ModuleStartRecoveryFailsInstanceIfRecoveryDoesNotHelp)
{
    const std::vector cStoredInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
    };

    mStorage.Init(cStoredInfos);

    // The instance of the item which can't be recovered fails with the recovery error, the instance which fails again
    // after the recovery fails with the integrity error.
    for (const auto& [installErr, numStarts, expectedErr] : std::vector<std::tuple<ErrorEnum, int, ErrorEnum>> {
             {ErrorEnum::eRuntime, 1, ErrorEnum::eRuntime},
             {ErrorEnum::eNone, 2, ErrorEnum::eIntegrity},
         }) {
        auto launcher = std::make_unique<Launcher>();

        auto err = launcher->Init(mAllocator, GetRuntimesArray(), mImageManager, mItemStatusProvider, mStatusHandler,
            mStatusHandler, mStorage, mOCISpec, mItemInfoProvider, mCloudConnection, mNetworkManager,
            mInstanceIDProvider, mResourceInfoProvider);
        ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

        EXPECT_CALL(mRuntime0, StartInstance).Times(numStarts).WillRepeatedly(Return(ErrorEnum::eIntegrity));
        EXPECT_CALL(mImageManager, InstallItem).WillOnce(Return(installErr));

        err = launcher->Start();
        ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

        // The statuses are set when the module start recovery begins: the instance being recovered isn't failed.
        err = mStatusHandler.WaitStatuses(mReceivedStatuses, cWaitTimeout);
        ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

        ASSERT_EQ(mReceivedStatuses.Size(), 1);
        EXPECT_NE(mReceivedStatuses[0].mState, InstanceStateEnum::eFailed) << mReceivedStatuses[0];

        // The statuses are set again when the module start recovery is finished.
        err = mStatusHandler.WaitStatuses(mReceivedStatuses, cWaitTimeout);
        ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

        ASSERT_EQ(mReceivedStatuses.Size(), 1);
        EXPECT_EQ(mReceivedStatuses[0].mState, InstanceStateEnum::eFailed) << mReceivedStatuses[0];
        EXPECT_TRUE(mReceivedStatuses[0].mError.Is(expectedErr)) << mReceivedStatuses[0];

        EXPECT_CALL(mRuntime0, StopInstance).WillOnce(Return(ErrorEnum::eNone));

        err = launcher->Stop();
        EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
    }
}

TEST_F(LauncherTest, StartWithDisconnectedCloudKeepsInstancesRunning)
{
    const std::vector cStoredInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
    };

    mStorage.Init(cStoredInfos);

    ExpectStartStopInstances();

    EXPECT_CALL(mCloudConnection, IsConnected).WillRepeatedly(Return(false));

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    ASSERT_EQ(mReceivedStatuses.Size(), 1);
    EXPECT_EQ(mReceivedStatuses[0].mState, InstanceStateEnum::eActive);

    auto err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, OfflineTTLSkipsInstanceOfUnknownRuntime)
{
    const std::vector cStoredInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
        CreateInstanceInfo("item1", 1, "1.0.0", "runtime1"),
    };

    mItemConfig.mOfflineTTL = Time::cMilliseconds;
    EXPECT_CALL(mOCISpec, LoadItemConfig)
        .WillRepeatedly(DoAll(SetArgReferee<1>(mItemConfig), Return(ErrorEnum::eNone)));

    mStorage.Init(cStoredInfos);

    EXPECT_CALL(mRuntime0, StartInstance).WillOnce(Invoke([](const InstanceInfo& instance, InstanceStatus& status) {
        SetInstanceStatus(instance, InstanceStateEnum::eActive, status);
        status.mRuntimeID = "unknown";

        return ErrorEnum::eNone;
    }));
    EXPECT_CALL(mRuntime1, StartInstance).WillOnce(Invoke([](const InstanceInfo& instance, InstanceStatus& status) {
        SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

        return ErrorEnum::eNone;
    }));

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    ASSERT_EQ(mReceivedStatuses.Size(), cStoredInfos.size());

    std::promise<void> stopPromise;
    std::atomic_bool   stopped {};

    EXPECT_CALL(mRuntime0, StopInstance).Times(0);
    EXPECT_CALL(mRuntime1, StopInstance(static_cast<const InstanceIdent&>(cStoredInfos[1]), _))
        .WillRepeatedly(Invoke([&](const InstanceIdent&, InstanceStatus&) {
            if (!stopped.exchange(true)) {
                stopPromise.set_value();
            }

            return ErrorEnum::eNone;
        }));

    mCloudConnectionListener->OnDisconnect();

    ASSERT_TRUE(stopPromise.get_future().wait_for(std::chrono::seconds(5)) == std::future_status::ready)
        << "Runtime1 StopInstance was not called";

    mCloudConnectionListener->OnConnect();

    auto err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, SendErrorsDoNotFailLaunch)
{
    const auto cInstance  = CreateInstanceInfo("item0", 0, "1.0.0", "runtime0");
    const auto cComponent = CreateInstanceStatus(CreateInstanceInfo("item1", 1, "1.0.0", "runtime1"),
        InstanceStateEnum::eInactive, UpdateItemTypeEnum::eComponent);

    ExpectStartStopInstances();

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    mStatusHandler.SetError(ErrorEnum::eWrongState);

    auto err = RunUpdate({}, {cInstance});
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), 1);
    EXPECT_EQ(mReceivedStatuses[0].mState, InstanceStateEnum::eActive);

    // The storage error is reported before the send error.
    mStorage.SetRemoveError(ErrorEnum::eFailed);

    err = mLauncher.OnInstancesStatusesReceived(Array<InstanceStatus>(&cComponent, 1));
    EXPECT_TRUE(err.Is(ErrorEnum::eFailed)) << tests::utils::ErrorToStr(err);

    mStorage.SetRemoveError(ErrorEnum::eNone);
    mStatusHandler.SetError(ErrorEnum::eNone);

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, ItemNotFittingInstallListIsNotInstalled)
{
    std::vector<InstanceInfo> startInfos;

    for (size_t i = 0; i <= cMaxNumUpdateItems; ++i) {
        startInfos.push_back(CreateInstanceInfo(String(("item" + std::to_string(i)).c_str()), i, "1.0.0", "runtime0"));
    }

    startInfos.back().mManifestDigest = "notInstalled";

    ExpectInstanceIDs();
    ExpectStartStopInstances();

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    // The install list can't hold the last item, so it isn't installed and its instance is prepared from the stored
    // content, which is missing.
    EXPECT_CALL(mImageManager, InstallItem).Times(cMaxNumUpdateItems).WillRepeatedly(Return(ErrorEnum::eNone));
    EXPECT_CALL(mImageManager, InstallItem(Field(&imagemanager::UpdateItemInfo::mID, startInfos.back().mItemID)))
        .Times(0);
    EXPECT_CALL(mItemInfoProvider, GetBlobPath(String("notInstalled"), _)).WillOnce(Return(ErrorEnum::eNotFound));

    auto err = RunUpdate({}, startInfos);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), startInfos.size());

    for (size_t i = 0; i < startInfos.size(); ++i) {
        const auto* status = FindStatus(startInfos[i]);
        ASSERT_NE(status, nullptr) << "index: " << i;

        if (i < cMaxNumUpdateItems) {
            EXPECT_EQ(status->mState, InstanceStateEnum::eActive) << *status;
        } else {
            EXPECT_EQ(status->mState, InstanceStateEnum::eFailed) << *status;
            EXPECT_TRUE(status->mError.Is(ErrorEnum::eNotFound)) << *status;
        }
    }

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, InstanceFailsOnTooManyNetworkHosts)
{
    const auto cInstance  = CreateInstanceInfo("item0", 0, "1.0.0", "runtime0");
    auto       itemConfig = std::make_unique<oci::ItemConfig>();

    for (const auto* name : {"resource0", "resource1"}) {
        itemConfig->mResources.EmplaceBack();
        itemConfig->mResources.Back().mName = name;
    }

    EXPECT_CALL(mOCISpec, LoadItemConfig)
        .WillRepeatedly(DoAll(SetArgReferee<1>(*itemConfig), Return(ErrorEnum::eNone)));

    ExpectStartStopInstances();

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    // Each resource provides the max number of hosts, so the hosts of both resources don't fit the network config.
    EXPECT_CALL(mResourceInfoProvider, GetResourceInfo)
        .Times(2)
        .WillRepeatedly(Invoke([](const String&, resourcemanager::ResourceInfo& info) {
            info.mHosts.Clear();

            for (size_t i = 0; i < cMaxNumHosts; ++i) {
                if (auto err = info.mHosts.PushBack(Host("10.0.0.1", "host")); !err.IsNone()) {
                    return err;
                }
            }

            return Error(ErrorEnum::eNone);
        }));
    EXPECT_CALL(mNetworkManager, CreateInstanceNetwork).Times(0);
    EXPECT_CALL(mRuntime0, StartInstance).Times(0);

    auto err = RunUpdate({}, {cInstance});
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), 1);
    EXPECT_EQ(mReceivedStatuses[0].mState, InstanceStateEnum::eFailed);
    EXPECT_TRUE(mReceivedStatuses[0].mError.Is(ErrorEnum::eNoMemory))
        << tests::utils::ErrorToStr(mReceivedStatuses[0].mError);

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, IgnoresAlreadyExistAndNotFoundErrors)
{
    const std::vector cStartInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
        CreateInstanceInfo("item0", 1, "2.0.0", "runtime0"),
        CreateInstanceInfo("item1", 2, "1.0.0", "runtime1", UpdateItemTypeEnum::eComponent),
    };

    ExpectInstanceIDs();

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    EXPECT_CALL(mNetworkManager, CreateInstanceNetwork).WillRepeatedly(Return(ErrorEnum::eAlreadyExist));
    EXPECT_CALL(mNetworkManager, StartInstanceNetwork).WillRepeatedly(Return(ErrorEnum::eAlreadyExist));

    for (auto* runtime : {&mRuntime0, &mRuntime1}) {
        EXPECT_CALL(*runtime, StartInstance)
            .WillRepeatedly(Invoke([](const InstanceInfo& instance, InstanceStatus& status) {
                SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

                return Error(ErrorEnum::eAlreadyExist);
            }));
    }

    auto err = RunUpdate({}, cStartInfos);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), cStartInfos.size());

    for (const auto& status : mReceivedStatuses) {
        EXPECT_EQ(status.mState, InstanceStateEnum::eActive) << status;
    }

    EXPECT_CALL(mNetworkManager, CreateInstanceNetwork).Times(0);

    err = RunUpdate({}, cStartInfos);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), cStartInfos.size());

    for (const auto& status : mReceivedStatuses) {
        EXPECT_EQ(status.mState, InstanceStateEnum::eActive) << status;
    }

    EXPECT_CALL(mRuntime0, StopInstance).Times(2).WillRepeatedly(Return(ErrorEnum::eNotFound));
    EXPECT_CALL(mNetworkManager, StopInstanceNetwork).Times(2).WillRepeatedly(Return(ErrorEnum::eNotFound));
    EXPECT_CALL(mImageManager, RemoveItem(String("item0"), String("1.0.0"))).WillOnce(Return(ErrorEnum::eNotFound));
    EXPECT_CALL(mImageManager, RemoveItem(String("item0"), String("2.0.0"))).WillOnce(Return(ErrorEnum::eNotFound));

    err = RunUpdate({cStartInfos[0], cStartInfos[1]}, {cStartInfos[2]});
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), 1);
    EXPECT_EQ(static_cast<const InstanceIdent&>(mReceivedStatuses[0]), cStartInfos[2]);

    EXPECT_CALL(mRuntime1, StopInstance).WillRepeatedly(Return(ErrorEnum::eNone));

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, NetworkBatchFlushErrorIgnoresNotFoundNetwork)
{
    const auto cInstance = CreateInstanceInfo("item0", 0, "1.0.0", "runtime0");

    ExpectInstanceIDs();
    ExpectStartStopInstances();

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    EXPECT_CALL(mNetworkManager, FlushBatch(_))
        .WillRepeatedly(DoAll(WithArg<0>([](auto& failedInstanceIDs) { failedInstanceIDs.PushBack("item0_0"); }),
            Return(ErrorEnum::eNone)));
    EXPECT_CALL(mNetworkManager, StopInstanceNetwork(String("item0_0"), _))
        .Times(AtLeast(1))
        .WillRepeatedly(Return(ErrorEnum::eNotFound));
    EXPECT_CALL(mRuntime0, StartInstance).Times(0);

    auto err = RunUpdate({}, {cInstance});
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), 1);
    EXPECT_EQ(mReceivedStatuses[0].mState, InstanceStateEnum::eFailed);
    EXPECT_TRUE(mReceivedStatuses[0].mError.Is(ErrorEnum::eFailed))
        << tests::utils::ErrorToStr(mReceivedStatuses[0].mError);

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, StartStageDoesNotRepairItemRepairedAtPrepareStage)
{
    auto instance0 = CreateInstanceInfo("item0", 0, "1.0.0", "runtime0");
    auto instance1 = CreateInstanceInfo("item1", 1, "1.0.0", "runtime0");

    instance0.mManifestDigest = "digest0";
    instance1.mManifestDigest = "digest1";

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    EXPECT_CALL(mItemStatusProvider, GetItemsStatuses).WillOnce(Invoke(ItemsInstalled({"item0", "item1"})));

    // The item0 content is broken at the prepare stage.
    EXPECT_CALL(mItemInfoProvider, GetBlobPath(String("digest0"), _))
        .WillOnce(Return(ErrorEnum::eIntegrity))
        .WillRepeatedly(Return(ErrorEnum::eNone));

    // The item0 instance fails on each start, the item1 instance fails on the first start only.
    std::atomic_int brokenItem1Starts {1};

    EXPECT_CALL(mRuntime0, StartInstance)
        .Times(3)
        .WillRepeatedly(Invoke([&brokenItem1Starts](const InstanceInfo& instance, InstanceStatus& status) {
            if (instance.mItemID == "item0" || brokenItem1Starts-- > 0) {
                return Error(ErrorEnum::eIntegrity);
            }

            SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

            return Error(ErrorEnum::eNone);
        }));

    EXPECT_CALL(mImageManager, InstallItem(Field(&imagemanager::UpdateItemInfo::mID, String("item0"))))
        .WillOnce(Return(ErrorEnum::eNone));
    EXPECT_CALL(mImageManager, InstallItem(Field(&imagemanager::UpdateItemInfo::mID, String("item1"))))
        .WillOnce(Return(ErrorEnum::eNone));

    auto err = RunUpdate({}, {instance0, instance1});
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), 2);

    const auto* status = FindStatus(instance0);
    ASSERT_NE(status, nullptr);
    EXPECT_EQ(status->mState, InstanceStateEnum::eFailed);
    EXPECT_TRUE(status->mError.Is(ErrorEnum::eIntegrity)) << tests::utils::ErrorToStr(status->mError);

    status = FindStatus(instance1);
    ASSERT_NE(status, nullptr);
    EXPECT_EQ(status->mState, InstanceStateEnum::eActive);

    EXPECT_CALL(mRuntime0, StopInstance).WillRepeatedly(Return(ErrorEnum::eNone));

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, StartFailsOnUpdateInstancesAllocationError)
{
    auto err = InitLauncher();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    // The allocations before the launch are the stored instances and the instances of both runtimes.
    mAllocator.Fail(TestAllocator::cAnySize, 3);

    err = mLauncher.Start();
    EXPECT_TRUE(err.Is(ErrorEnum::eNoMemory)) << tests::utils::ErrorToStr(err);
    EXPECT_EQ(mAllocator.NumFailed(), 1);

    // The cloud connection listener is subscribed before the launch, so it's subscribed although the launch failed.
    EXPECT_NE(mCloudConnectionListener, nullptr);

    // The failed launch is finished, so the statuses don't wait for it.
    err = mLauncher.GetInstancesStatuses(mReceivedStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
    EXPECT_TRUE(mReceivedStatuses.IsEmpty());

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, InstanceIsNotAddedWhenInstancesAreFull)
{
    auto                      cStoredInfo = CreateInstanceInfo("item0", 0, "1.0.0", "runtime0");
    std::vector<InstanceInfo> startInfos;

    cStoredInfo.mPersistent = true;

    for (size_t i = 0; i < cMaxNumInstances; ++i) {
        startInfos.push_back(CreateInstanceInfo("component", i, "1.0.0", "runtime1", UpdateItemTypeEnum::eComponent));
    }

    mStorage.Init({cStoredInfo});

    ExpectInstanceIDs();
    ExpectStartStopInstances();

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    // The persistent stored instance is kept running, so the last requested instance doesn't fit the instances list.
    EXPECT_CALL(mRuntime1, StartInstance).Times(cMaxNumInstances - 1);

    mStatusHandler.ClearStatuses();

    auto err = mLauncher.RunInstances(Array<InstanceInfo>(startInfos.data(), startInfos.size()), mRunStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_EQ(mRunStatuses.Size(), cMaxNumInstances);
    EXPECT_EQ(FindStatus(cStoredInfo, mRunStatuses), &mRunStatuses[0]);

    err = mStatusHandler.WaitStatuses(mReceivedStatuses, cWaitTimeout);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mLauncher.GetInstancesStatuses(mReceivedStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), cMaxNumInstances);
    EXPECT_NE(FindStatus(cStoredInfo), nullptr);
    EXPECT_EQ(FindStatus(startInfos.back()), nullptr);

    for (const auto& status : mReceivedStatuses) {
        EXPECT_EQ(status.mState, InstanceStateEnum::eActive) << status;
    }

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, RepairsLimitedNumberOfItemsPerRequest)
{
    std::vector<InstanceInfo> startInfos;
    std::vector<std::string>  itemIDs;

    for (size_t i = 0; i <= cMaxNumUpdateItems; ++i) {
        itemIDs.push_back("item" + std::to_string(i));
        startInfos.push_back(CreateInstanceInfo(String(itemIDs.back().c_str()), i, "1.0.0", "runtime0"));
    }

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    EXPECT_CALL(mItemStatusProvider, GetItemsStatuses).WillOnce(Invoke(ItemsInstalled(itemIDs)));

    std::mutex            mutex;
    std::set<std::string> startedItems;

    EXPECT_CALL(mRuntime0, StartInstance)
        .WillRepeatedly(Invoke([&](const InstanceInfo& instance, InstanceStatus& status) {
            std::lock_guard lock {mutex};

            if (startedItems.insert(instance.mItemID.CStr()).second) {
                return Error(ErrorEnum::eIntegrity);
            }

            SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

            return Error(ErrorEnum::eNone);
        }));

    // The repair list holds the max number of update items, the item which doesn't fit it is not repaired.
    EXPECT_CALL(mImageManager, InstallItem).Times(cMaxNumUpdateItems).WillRepeatedly(Return(ErrorEnum::eNone));

    auto err = RunUpdate({}, startInfos);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), startInfos.size());

    for (size_t i = 0; i < startInfos.size(); ++i) {
        const auto* status = FindStatus(startInfos[i]);
        ASSERT_NE(status, nullptr) << "index: " << i;

        if (i < cMaxNumUpdateItems) {
            EXPECT_EQ(status->mState, InstanceStateEnum::eActive) << *status;
        } else {
            EXPECT_EQ(status->mState, InstanceStateEnum::eFailed) << *status;
            EXPECT_TRUE(status->mError.Is(ErrorEnum::eIntegrity)) << *status;
        }
    }

    EXPECT_CALL(mRuntime0, StopInstance).WillRepeatedly(Return(ErrorEnum::eNone));

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, RepairsEachVersionOfItem)
{
    const std::vector cStartInfos = {
        CreateInstanceInfo("item0", 0, "1.0.0", "runtime0"),
        CreateInstanceInfo("item0", 1, "2.0.0", "runtime0"),
    };

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    EXPECT_CALL(mItemStatusProvider, GetItemsStatuses).WillOnce(Invoke(ItemsInstalled({"item0"})));

    std::atomic_int brokenStarts {static_cast<int>(cStartInfos.size())};

    EXPECT_CALL(mRuntime0, StartInstance)
        .Times(cStartInfos.size() * 2)
        .WillRepeatedly(Invoke([&brokenStarts](const InstanceInfo& instance, InstanceStatus& status) {
            if (brokenStarts-- > 0) {
                return Error(ErrorEnum::eIntegrity);
            }

            SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

            return Error(ErrorEnum::eNone);
        }));

    EXPECT_CALL(mImageManager, InstallItem(Field(&imagemanager::UpdateItemInfo::mVersion, String("1.0.0"))))
        .WillOnce(Return(ErrorEnum::eNone));
    EXPECT_CALL(mImageManager, InstallItem(Field(&imagemanager::UpdateItemInfo::mVersion, String("2.0.0"))))
        .Times(2)
        .WillRepeatedly(Return(ErrorEnum::eNone));

    auto err = RunUpdate({}, cStartInfos);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), cStartInfos.size());

    for (const auto& status : mReceivedStatuses) {
        EXPECT_EQ(status.mState, InstanceStateEnum::eActive) << status;
    }

    EXPECT_CALL(mRuntime0, StopInstance).WillRepeatedly(Return(ErrorEnum::eNone));

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, StopCancelsInstallsUntilTheyReturn)
{
    const auto cInstance = CreateInstanceInfo("item0", 0, "1.0.0", "runtime0");

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    std::promise<void> installStarted;
    std::promise<void> installCanceled;
    auto               installCanceledFuture = installCanceled.get_future();
    std::atomic_int    numCancels {};

    // The install ignores the first cancel, so the launcher cancels it again.
    EXPECT_CALL(mImageManager, InstallItem).WillOnce(Invoke([&](const imagemanager::UpdateItemInfo&) {
        installStarted.set_value();
        installCanceledFuture.wait();

        return ErrorEnum::eCanceled;
    }));
    EXPECT_CALL(mImageManager, Cancel).Times(2).WillRepeatedly(Invoke([&]() {
        if (++numCancels == 2) {
            installCanceled.set_value();
        }

        return ErrorEnum::eNone;
    }));
    EXPECT_CALL(mRuntime0, StartInstance).Times(0);
    EXPECT_CALL(mRuntime0, StopInstance).WillOnce(Return(ErrorEnum::eNone));

    auto err = UpdateInstances({}, Array<InstanceInfo>(&cInstance, 1));
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    installStarted.get_future().wait();

    err = mLauncher.Stop();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    err = mStatusHandler.WaitStatuses(mReceivedStatuses, cWaitTimeout);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), 1);
    EXPECT_EQ(mReceivedStatuses[0].mState, InstanceStateEnum::eFailed);
    EXPECT_TRUE(mReceivedStatuses[0].mError.Is(ErrorEnum::eCanceled))
        << tests::utils::ErrorToStr(mReceivedStatuses[0].mError);
}

TEST_F(LauncherTest, OfflineTTLStopsOnlyExpiredInstances)
{
    const auto cExpiredInfo = CreateInstanceInfo("item0", 0, "1.0.0", "runtime0");
    const auto cRunningInfo = CreateInstanceInfo("item1", 1, "1.0.0", "runtime1");
    auto       itemConfig   = std::make_unique<oci::ItemConfig>();

    itemConfig->mOfflineTTL = Time::cMilliseconds;

    EXPECT_CALL(mOCISpec, LoadItemConfig)
        .WillRepeatedly(DoAll(SetArgReferee<1>(*itemConfig), Return(ErrorEnum::eNone)));

    mStorage.Init({cExpiredInfo});

    ExpectStartStopInstances();

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    itemConfig->mOfflineTTL = Time::cHours;

    EXPECT_CALL(mOCISpec, LoadItemConfig)
        .WillRepeatedly(DoAll(SetArgReferee<1>(*itemConfig), Return(ErrorEnum::eNone)));

    auto err = RunUpdate({}, {cExpiredInfo, cRunningInfo});
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), 2);

    std::promise<void> stopPromise;

    EXPECT_CALL(mRuntime1, StopInstance).Times(0);
    EXPECT_CALL(mRuntime0, StopInstance(static_cast<const InstanceIdent&>(cExpiredInfo), _))
        .WillOnce(Invoke([&](const InstanceIdent& instance, InstanceStatus& status) {
            SetInstanceStatus(instance, InstanceStateEnum::eInactive, status);

            stopPromise.set_value();

            return ErrorEnum::eNone;
        }));

    mCloudConnectionListener->OnDisconnect();

    ASSERT_TRUE(stopPromise.get_future().wait_for(std::chrono::seconds(5)) == std::future_status::ready)
        << "Runtime0 StopInstance was not called";

    err = mLauncher.GetInstancesStatuses(mReceivedStatuses);
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    const auto* status = FindStatus(cRunningInfo);
    ASSERT_NE(status, nullptr);
    EXPECT_EQ(status->mState, InstanceStateEnum::eActive);

    EXPECT_CALL(mRuntime0, StopInstance).WillRepeatedly(Return(ErrorEnum::eNone));
    EXPECT_CALL(mRuntime1, StopInstance).WillOnce(Return(ErrorEnum::eNone));

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, InstanceFailedToLoadConfigsOnModuleStartIsPreparedAgain)
{
    const auto cStoredInfo = CreateInstanceInfo("item0", 0, "1.0.0", "runtime0");

    mStorage.Init({cStoredInfo});

    ExpectStartStopInstances();

    // The configs of the stored instance are loaded by its start: the error other than the integrity one fails the
    // instance without the recovery.
    EXPECT_CALL(mItemInfoProvider, GetBlobPath).WillRepeatedly(Return(ErrorEnum::eFailed));
    EXPECT_CALL(mRuntime0, StartInstance).Times(0);
    EXPECT_CALL(mImageManager, InstallItem).Times(0);

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    ASSERT_EQ(mReceivedStatuses.Size(), 1);
    EXPECT_EQ(mReceivedStatuses[0].mState, InstanceStateEnum::eFailed);
    EXPECT_TRUE(mReceivedStatuses[0].mError.Is(ErrorEnum::eFailed)) << mReceivedStatuses[0];

    // The failed instance is prepared and started again on the next request.
    EXPECT_CALL(mItemStatusProvider, GetItemsStatuses).WillOnce(Invoke(ItemsInstalled({"item0"})));
    EXPECT_CALL(mItemInfoProvider, GetBlobPath).WillRepeatedly(Return(ErrorEnum::eNone));
    EXPECT_CALL(mNetworkManager, CreateInstanceNetwork).WillOnce(Return(ErrorEnum::eNone));
    EXPECT_CALL(mRuntime0, StartInstance).WillOnce(Invoke([](const InstanceInfo& instance, InstanceStatus& status) {
        SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

        return ErrorEnum::eNone;
    }));

    auto err = RunUpdate({}, {cStoredInfo});
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    ASSERT_EQ(mReceivedStatuses.Size(), 1);
    EXPECT_EQ(mReceivedStatuses[0].mState, InstanceStateEnum::eActive);

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, RuntimeDependencies)
{
    // base: no dependencies, app: depends on local base, remote-user: depends on remote item of other node,
    // done-user: depends on not supported completed condition.
    const std::map<std::string, std::vector<oci::RuntimeDependency>> cDeps = {
        {"app", {CreateDependency("base", ">=1.0.0,<2.0.0")}},
        {"remote-user", {CreateDependency("remote", ">=1.1.0")}},
        {"done-user", {CreateDependency("base", "", oci::DependencyConditionEnum::eCompleted)}},
    };

    const auto cBase       = CreateDependentInfo("base");
    const auto cApp        = CreateDependentInfo("app");
    const auto cRemoteUser = CreateDependentInfo("remote-user");
    const auto cDoneUser   = CreateDependentInfo("done-user");

    ExpectItemDependencies(cDeps, {"base", "app", "remote-user", "done-user"});

    std::promise<void> remoteUserStarted;

    EXPECT_CALL(mRuntime0, StartInstance)
        .WillRepeatedly(Invoke([&](const InstanceInfo& instance, InstanceStatus& status) {
            SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

            if (instance.mItemID == "remote-user") {
                remoteUserStarted.set_value();
            }

            return ErrorEnum::eNone;
        }));
    EXPECT_CALL(mRuntime0, StopInstance).WillRepeatedly(Return(ErrorEnum::eNone));

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    auto err = RunUpdate({}, {cBase, cApp, cRemoteUser, cDoneUser});
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    // The local dependency is started by the launch, so its dependent is started when the dependency status is set.
    EXPECT_TRUE(WaitInstanceState(cBase, InstanceStateEnum::eActive));
    EXPECT_TRUE(WaitInstanceState(cApp, InstanceStateEnum::eActive));

    // The completed condition isn't supported.
    EXPECT_TRUE(WaitInstanceState(cDoneUser, InstanceStateEnum::eFailed));

    // The instance waits until the remote dependency of the matching version is active.
    EXPECT_TRUE(WaitInstanceState(cRemoteUser, InstanceStateEnum::eDependency));

    // The active instance of the dependency item ID but of another type doesn't satisfy the dependency.
    auto remoteStatus
        = CreateInstanceStatus(CreateInstanceInfo("remote", 0, "1.5.0", "runtime0", UpdateItemTypeEnum::eComponent),
            InstanceStateEnum::eActive, UpdateItemTypeEnum::eComponent);
    remoteStatus.mNodeID = "node2";

    mStatusHandler.SetOtherNodeInstanceStatus(remoteStatus);

    remoteStatus
        = CreateInstanceStatus(CreateInstanceInfo("remote", 0, "1.0.0", "runtime0"), InstanceStateEnum::eActive);
    remoteStatus.mNodeID = "node2";

    mStatusHandler.SetOtherNodeInstanceStatus(remoteStatus);

    remoteStatus.mVersion = "1.2.0";
    remoteStatus.mState   = InstanceStateEnum::eActivating;

    mStatusHandler.SetOtherNodeInstanceStatus(remoteStatus);

    auto remoteUserFuture = remoteUserStarted.get_future();

    EXPECT_EQ(remoteUserFuture.wait_for(std::chrono::milliseconds(200)), std::future_status::timeout);
    EXPECT_TRUE(WaitInstanceState(cRemoteUser, InstanceStateEnum::eDependency));

    remoteStatus.mState = InstanceStateEnum::eActive;

    mStatusHandler.SetOtherNodeInstanceStatus(remoteStatus);

    EXPECT_EQ(remoteUserFuture.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    EXPECT_TRUE(WaitInstanceState(cRemoteUser, InstanceStateEnum::eActive));

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, RuntimeDependenciesStartInParallel)
{
    const std::map<std::string, std::vector<oci::RuntimeDependency>> cDeps = {
        {"user0", {CreateDependency("remote")}},
        {"user1", {CreateDependency("remote")}},
    };

    const auto cUser0 = CreateDependentInfo("user0");
    const auto cUser1 = CreateDependentInfo("user1");

    ExpectItemDependencies(cDeps, {"user0", "user1"});

    std::mutex              startMutex;
    std::condition_variable startCondVar;
    size_t                  numStarting = 0;

    // Each dependent instance start waits until the other one is starting too.
    EXPECT_CALL(mRuntime0, StartInstance)
        .WillRepeatedly(Invoke([&](const InstanceInfo& instance, InstanceStatus& status) {
            SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

            std::unique_lock lock {startMutex};

            numStarting++;
            startCondVar.notify_all();

            if (!startCondVar.wait_for(lock, std::chrono::seconds(2), [&]() { return numStarting == 2; })) {
                return ErrorEnum::eTimeout;
            }

            return ErrorEnum::eNone;
        }));
    EXPECT_CALL(mRuntime0, StopInstance).WillRepeatedly(Return(ErrorEnum::eNone));

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    auto err = RunUpdate({}, {cUser0, cUser1});
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_TRUE(WaitInstanceState(cUser0, InstanceStateEnum::eDependency));
    EXPECT_TRUE(WaitInstanceState(cUser1, InstanceStateEnum::eDependency));

    auto remoteStatus
        = CreateInstanceStatus(CreateInstanceInfo("remote", 0, "1.0.0", "runtime0"), InstanceStateEnum::eActive);
    remoteStatus.mNodeID = "node2";

    mStatusHandler.SetOtherNodeInstanceStatus(remoteStatus);

    EXPECT_TRUE(WaitInstanceState(cUser0, InstanceStateEnum::eActive));
    EXPECT_TRUE(WaitInstanceState(cUser1, InstanceStateEnum::eActive));

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, RunningDependentKeepsStateOnNextRequest)
{
    const std::map<std::string, std::vector<oci::RuntimeDependency>> cDeps = {
        {"user", {CreateDependency("remote")}},
    };

    const auto cUser  = CreateDependentInfo("user");
    const auto cOther = CreateDependentInfo("other");

    ExpectItemDependencies(cDeps, {"user", "other"});
    ExpectStartStopInstances();

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    auto remoteStatus
        = CreateInstanceStatus(CreateInstanceInfo("remote", 0, "1.0.0", "runtime0"), InstanceStateEnum::eActive);
    remoteStatus.mNodeID = "node2";

    mStatusHandler.SetOtherNodeInstanceStatus(remoteStatus);

    auto err = RunUpdate({}, {cUser});
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_TRUE(WaitInstanceState(cUser, InstanceStateEnum::eActive));

    // The started condition is satisfied once: the running dependent keeps running when the dependency fails.
    remoteStatus.mState = InstanceStateEnum::eFailed;

    mStatusHandler.SetOtherNodeInstanceStatus(remoteStatus);

    err = RunUpdate({}, {cOther});
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    const auto* status = FindStatus(cUser);
    ASSERT_NE(status, nullptr);
    EXPECT_EQ(status->mState, InstanceStateEnum::eActive);

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

TEST_F(LauncherTest, RunInstancesIsAnsweredDuringDependencyStart)
{
    const std::map<std::string, std::vector<oci::RuntimeDependency>> cDeps = {
        {"user", {CreateDependency("remote")}},
    };

    const auto cUser  = CreateDependentInfo("user");
    const auto cOther = CreateDependentInfo("other");

    ExpectItemDependencies(cDeps, {"user", "other"});

    std::promise<void> userStarting;
    std::promise<void> userStartReleased;
    std::atomic_bool   userStarted {};
    auto               userStartReleasedFuture = userStartReleased.get_future().share();

    // The dependent instance start blocks until it is released.
    EXPECT_CALL(mRuntime0, StartInstance)
        .WillRepeatedly(Invoke([&](const InstanceInfo& instance, InstanceStatus& status) {
            SetInstanceStatus(instance, InstanceStateEnum::eActive, status);

            if (instance.mItemID == "user" && !userStarted.exchange(true)) {
                userStarting.set_value();
                userStartReleasedFuture.wait();
            }

            return ErrorEnum::eNone;
        }));
    EXPECT_CALL(mRuntime0, StopInstance).WillRepeatedly(Return(ErrorEnum::eNone));

    StartLauncher();
    ASSERT_FALSE(HasFatalFailure());

    auto err = RunUpdate({}, {cUser});
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_TRUE(WaitInstanceState(cUser, InstanceStateEnum::eDependency));

    auto remoteStatus
        = CreateInstanceStatus(CreateInstanceInfo("remote", 0, "1.0.0", "runtime0"), InstanceStateEnum::eActive);
    remoteStatus.mNodeID = "node2";

    mStatusHandler.SetOtherNodeInstanceStatus(remoteStatus);

    ASSERT_EQ(userStarting.get_future().wait_for(std::chrono::seconds(5)), std::future_status::ready);

    // The request is answered while the dependent instance is being started.
    auto result = std::async(std::launch::async, [&]() {
        const std::vector cInstances = {cUser, cOther};

        return UpdateInstances({}, Array<InstanceInfo>(cInstances.data(), cInstances.size()));
    });

    EXPECT_EQ(result.wait_for(std::chrono::seconds(1)), std::future_status::ready);

    userStartReleased.set_value();

    err = result.get();
    ASSERT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);

    EXPECT_TRUE(WaitInstanceState(cUser, InstanceStateEnum::eActive));
    EXPECT_TRUE(WaitInstanceState(cOther, InstanceStateEnum::eActive));

    err = mLauncher.Stop();
    EXPECT_TRUE(err.IsNone()) << tests::utils::ErrorToStr(err);
}

} // namespace aos::sm::launcher
