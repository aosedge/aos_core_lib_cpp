/*
 * Copyright (C) 2025 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef AOS_CM_LAUNCHER_STUBS_INSTANCERUNNERSTUB_HPP_
#define AOS_CM_LAUNCHER_STUBS_INSTANCERUNNERSTUB_HPP_

#include <algorithm>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <gmock/gmock.h>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <core/cm/launcher/itf/instancerunner.hpp>
#include <core/cm/launcher/itf/instancestatusreceiver.hpp>
#include <core/common/tools/logger.hpp>
#include <core/common/types/instance.hpp>

namespace aos::cm::launcher {

class InstanceRunnerStub : public InstanceRunnerItf {
public:
    struct NodeRunRequest {
        std::vector<aos::InstanceInfo> mInstances;

        bool operator==(const NodeRunRequest& other) const { return mInstances == other.mInstances; }

        bool operator!=(const NodeRunRequest& other) const { return !(*this == other); }
    };

    void Init(InstanceStatusReceiverItf& statusReceiver, bool autoUpdateStatuses = true,
        aos::InstanceStateEnum initialState = aos::InstanceStateEnum::eActivating)
    {
        mNodeInstances.clear();
        mNodeStatuses.clear();
        mInstanceStatuses.clear();
        mPersistentComponents.clear();
        mAutoUpdateStatuses = autoUpdateStatuses;
        mStatusReceiver     = &statusReceiver;
        mInitialState       = initialState;
    }

    ~InstanceRunnerStub() { JoinThreads(); }

    void JoinThreads()
    {
        std::vector<std::thread> threads;

        {
            std::lock_guard lock {mThreadsMutex};

            threads.swap(mThreads);
        }

        for (auto& thread : threads) {
            thread.join();
        }
    }

    const std::map<std::string, NodeRunRequest>& GetRunRequests() const { return mNodeInstances; }

    bool WaitForRunRequests(
        const std::map<std::string, NodeRunRequest>& expectedRequests, std::chrono::milliseconds timeout) const
    {
        std::unique_lock lock {mMutex};

        return mRunRequestsCondVar.wait_for(lock, timeout, [&]() { return mNodeInstances == expectedRequests; });
    }

    void SetAutoUpdateStatuses(bool enable)
    {
        std::lock_guard lock {mMutex};

        mAutoUpdateStatuses = enable;
    }

    void SetInstanceStatuses(const std::vector<InstanceStatus>& statuses)
    {
        std::lock_guard lock {mMutex};

        mInstanceStatuses = statuses;
    }

    void SetPersistentComponents(const std::vector<InstanceStatus>& persistentComponents)
    {
        std::lock_guard lock {mMutex};

        mPersistentComponents = persistentComponents;
    }

    void SendInitialStatuses(const String& nodeID)
    {
        if (mStatusReceiver != nullptr) {
            mStatusReceiver->OnNodeInstancesStatusesReceived(nodeID, Array<InstanceStatus>());
        }
    }

    MOCK_METHOD(void, OnRunRequest, ());

    // InstanceRunnerItf
    Error RunInstances(const String& nodeID, const Array<aos::InstanceInfo>& instances) override
    {
        {
            std::lock_guard lock {mMutex};

            // Update the map with nodeID -> node run request
            NodeRunRequest& nodeRequest = mNodeInstances[nodeID.CStr()];
            nodeRequest.mInstances.assign(instances.begin(), instances.end());

            mRunRequestsCondVar.notify_all();
        }

        if (mStatusReceiver != nullptr) {
            std::shared_ptr<std::vector<InstanceStatus>> statuses;
            std::shared_ptr<std::vector<InstanceStatus>> initialStatuses;

            {
                std::lock_guard lock {mMutex};

                if (mAutoUpdateStatuses) {
                    mInstanceStatuses.clear();
                    mInstanceStatuses.reserve(instances.Size() + mPersistentComponents.size());

                    for (const auto& inst : instances) {
                        InstanceStatus status;

                        static_cast<InstanceIdent&>(status) = static_cast<const InstanceIdent&>(inst);
                        status.mNodeID                      = nodeID;
                        status.mRuntimeID                   = inst.mRuntimeID;
                        status.mManifestDigest              = inst.mManifestDigest;
                        status.mState                       = mInitialState;
                        status.mError                       = ErrorEnum::eNone;

                        ConvertEnvVarsToStatuses(inst.mEnvVars, status.mEnvVarsStatuses);

                        mInstanceStatuses.push_back(status);
                    }

                    for (const auto& persistent : mPersistentComponents) {
                        mInstanceStatuses.push_back(persistent);
                    }
                }

                statuses = std::make_shared<std::vector<InstanceStatus>>(mInstanceStatuses);

                initialStatuses = std::make_shared<std::vector<InstanceStatus>>(
                    mAutoUpdateStatuses ? GetInitialStatuses(nodeID.CStr(), *statuses) : *statuses);
                mNodeStatuses[nodeID.CStr()] = *statuses;
            }

            OnRunRequest();

            std::lock_guard lock {mThreadsMutex};

            // As SM does, report the last statuses for unchanged instances and activating state for new or changed
            // ones before the request is finished, then the final statuses. The launcher handles them when it releases
            // its lock, as the SM controller queues the received statuses.
            mThreads.emplace_back([receiver = mStatusReceiver, nodeID, initialStatuses, statuses]() mutable {
                receiver->OnNodeInstancesStatusesReceived(
                    nodeID, Array<InstanceStatus>(initialStatuses->data(), initialStatuses->size()));
                receiver->OnNodeInstancesStatusesReceived(
                    nodeID, Array<InstanceStatus>(statuses->data(), statuses->size()));
            });
        }

        return ErrorEnum::eNone;
    }

private:
    std::vector<InstanceStatus> GetInitialStatuses(
        const std::string& nodeID, const std::vector<InstanceStatus>& statuses) const
    {
        std::vector<InstanceStatus> result;

        const auto  it           = mNodeStatuses.find(nodeID);
        const auto* lastStatuses = it != mNodeStatuses.end() ? &it->second : nullptr;

        for (auto status : statuses) {
            if (!status.mPersistent) {
                bool unchanged = lastStatuses != nullptr
                    && std::any_of(lastStatuses->begin(), lastStatuses->end(), [&status](const InstanceStatus& last) {
                           return static_cast<const InstanceIdent&>(last) == static_cast<const InstanceIdent&>(status)
                               && last.mRuntimeID == status.mRuntimeID
                               && last.mManifestDigest == status.mManifestDigest;
                       });

                if (!unchanged) {
                    status.mState = aos::InstanceStateEnum::eActivating;
                }
            }

            result.push_back(status);
        }

        return result;
    }

    void ConvertEnvVarsToStatuses(const aos::EnvVarArray& envVars, aos::EnvVarStatusArray& envVarsStatuses) const
    {
        envVarsStatuses.Clear();

        for (const auto& envVar : envVars) {
            aos::EnvVarStatus envVarStatus;

            envVarStatus.mName  = envVar.mName;
            envVarStatus.mError = ErrorEnum::eNone;

            auto err = envVarsStatuses.PushBack(envVarStatus);
            assert(err.IsNone());
            (void)err;
        }
    }

    mutable std::mutex              mMutex;
    std::mutex                      mThreadsMutex;
    std::vector<std::thread>        mThreads;
    mutable std::condition_variable mRunRequestsCondVar;

    std::map<std::string, NodeRunRequest>              mNodeInstances {};
    std::map<std::string, std::vector<InstanceStatus>> mNodeStatuses {};
    InstanceStatusReceiverItf*                         mStatusReceiver {};

    bool                        mAutoUpdateStatuses {true};
    std::vector<InstanceStatus> mInstanceStatuses {};
    std::vector<InstanceStatus> mPersistentComponents {};
    aos::InstanceStateEnum      mInitialState {aos::InstanceStateEnum::eActivating};
};

} // namespace aos::cm::launcher

#endif
