/*
 * Copyright (C) 2026 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef AOS_CORE_SM_LAUNCHER_TESTS_STUBS_STATUSHANDLERSTUB_HPP_
#define AOS_CORE_SM_LAUNCHER_TESTS_STUBS_STATUSHANDLERSTUB_HPP_

#include <condition_variable>
#include <mutex>
#include <queue>

#include <core/common/statushandler/itf/handler.hpp>
#include <core/common/types/instance.hpp>

namespace aos::sm::launcher {

/**
 * Status handler stub: queues the set node instances statuses and each set instance status.
 */
class StatusHandlerStub : public aos::statushandler::HandlerItf {
public:
    void SetError(const Error& err)
    {
        std::lock_guard lock {mMutex};

        mError = err;
    }

    Error SetInstanceStatus(const aos::InstanceStatus& status) override
    {
        std::lock_guard lock {mMutex};

        InstanceStatusArray statuses;

        statuses.PushBack(status);
        mStatusesQueue.push(statuses);
        mCondVar.notify_one();

        return mError;
    }

    Error SetNodeInstancesStatuses(const String& nodeID, const Array<aos::InstanceStatus>& statuses) override
    {
        (void)nodeID;

        std::lock_guard lock {mMutex};

        mStatusesQueue.push(statuses);
        mCondVar.notify_one();

        return mError;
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
    std::mutex                      mMutex;
    std::condition_variable         mCondVar;
    std::queue<InstanceStatusArray> mStatusesQueue;
    Error                           mError;
};

} // namespace aos::sm::launcher

#endif
