/*
 * Copyright (C) 2026 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef AOS_CORE_SM_LAUNCHER_TESTS_STUBS_STATUSHANDLERSTUB_HPP_
#define AOS_CORE_SM_LAUNCHER_TESTS_STUBS_STATUSHANDLERSTUB_HPP_

#include <algorithm>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <queue>
#include <vector>

#include <core/common/statushandler/itf/handler.hpp>
#include <core/common/statushandler/itf/provider.hpp>
#include <core/common/types/instance.hpp>

namespace aos::sm::launcher {

/**
 * Status handler stub: queues the set node instances statuses and each set instance status. It provides the set
 * statuses and the statuses of other nodes, and notifies the listener on each set status.
 */
class StatusHandlerStub : public aos::statushandler::HandlerItf, public aos::statushandler::ProviderItf {
public:
    void SetError(const Error& err)
    {
        std::lock_guard lock {mMutex};

        mError = err;
    }

    Error SetInstanceStatus(const aos::InstanceStatus& status) override
    {
        {
            std::lock_guard lock {mMutex};

            auto statuses = std::make_unique<InstanceStatusArray>();

            statuses->PushBack(status);
            mStatusesQueue.push(*statuses);
            mCondVar.notify_one();

            StoreStatus(status);
        }

        NotifyListener(status);

        return mError;
    }

    Error SetNodeInstancesStatuses(const String& nodeID, const Array<aos::InstanceStatus>& statuses) override
    {
        (void)nodeID;

        {
            std::lock_guard lock {mMutex};

            mStatusesQueue.push(statuses);
            mCondVar.notify_one();

            for (const auto& status : statuses) {
                StoreStatus(status);
            }
        }

        for (const auto& status : statuses) {
            NotifyListener(status);
        }

        return mError;
    }

    void SetOtherNodeInstanceStatus(const aos::InstanceStatus& status)
    {
        {
            std::lock_guard lock {mMutex};

            StoreStatus(status);
        }

        NotifyListener(status);
    }

    Error GetAllInstancesStatuses(Array<aos::InstanceStatus>& statuses) override
    {
        std::lock_guard lock {mMutex};

        statuses.Clear();

        for (const auto& status : mAllStatuses) {
            if (auto err = statuses.PushBack(status); !err.IsNone()) {
                return err;
            }
        }

        return ErrorEnum::eNone;
    }

    Error GetNodeInstancesStatuses(const String& nodeID, Array<aos::InstanceStatus>& statuses) override
    {
        std::lock_guard lock {mMutex};

        statuses.Clear();

        for (const auto& status : mAllStatuses) {
            if (status.mNodeID != nodeID) {
                continue;
            }

            if (auto err = statuses.PushBack(status); !err.IsNone()) {
                return err;
            }
        }

        return ErrorEnum::eNone;
    }

    Error SubscribeListener(aos::statushandler::ListenerItf& listener) override
    {
        std::lock_guard lock {mMutex};

        mListener = &listener;

        return ErrorEnum::eNone;
    }

    Error UnsubscribeListener(aos::statushandler::ListenerItf& listener) override
    {
        std::lock_guard lock {mMutex};

        if (mListener == &listener) {
            mListener = nullptr;
        }

        return ErrorEnum::eNone;
    }

    Error ClearOrphanStatuses() override { return ErrorEnum::eNone; }

    Error WaitStatuses(Array<InstanceStatus>& statuses, Duration timeout)
    {
        std::unique_lock lock {mMutex};

        if (!mCondVar.wait_for(lock, std::chrono::milliseconds(timeout.Milliseconds()),
                [this]() { return !mStatusesQueue.empty(); })) {
            return ErrorEnum::eTimeout;
        }

        statuses = mStatusesQueue.front();
        mStatusesQueue.pop();

        return ErrorEnum::eNone;
    }

    void ClearStatuses()
    {
        std::lock_guard lock {mMutex};

        mStatusesQueue = {};
    }

private:
    void StoreStatus(const aos::InstanceStatus& status)
    {
        auto it = std::find_if(mAllStatuses.begin(), mAllStatuses.end(), [&status](const aos::InstanceStatus& stored) {
            return static_cast<const InstanceIdent&>(stored) == static_cast<const InstanceIdent&>(status);
        });

        if (it != mAllStatuses.end()) {
            *it = status;

            return;
        }

        mAllStatuses.push_back(status);
    }

    void NotifyListener(const aos::InstanceStatus& status)
    {
        aos::statushandler::ListenerItf* listener {};

        {
            std::lock_guard lock {mMutex};

            listener = mListener;
        }

        if (listener) {
            listener->OnInstanceStatusChanged(status);
        }
    }

    std::vector<aos::InstanceStatus> mAllStatuses;
    aos::statushandler::ListenerItf* mListener {};
    std::mutex                       mMutex;
    std::condition_variable          mCondVar;
    std::queue<InstanceStatusArray>  mStatusesQueue;
    Error                            mError;
};

} // namespace aos::sm::launcher

#endif
