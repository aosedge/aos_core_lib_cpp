/*
 * Copyright (C) 2026 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef AOS_CORE_SM_LAUNCHER_TESTS_STUBS_STATUSHANDLERSTUB_HPP_
#define AOS_CORE_SM_LAUNCHER_TESTS_STUBS_STATUSHANDLERSTUB_HPP_

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include <core/common/statushandler/itf/statushandler.hpp>

namespace aos::sm::launcher {

/**
 * Status handler stub.
 *
 * Checks that the statuses belong to the expected node and stores them without the node ID, so they can be compared
 * with the statuses of the launcher.
 */
class StatusHandlerStub : public aos::statushandler::HandlerItf {
public:
    explicit StatusHandlerStub(const char* nodeID)
        : mNodeID(nodeID)
    {
    }

    void SetError(const Error& err)
    {
        std::lock_guard lock {mMutex};

        mError = err;
    }

    Error SetNodeInstancesStatuses(const String& nodeID, const Array<InstanceStatus>& statuses) override
    {
        std::lock_guard lock {mMutex};

        EXPECT_EQ(nodeID, mNodeID.c_str());

        mStatusesQueue.push_back({std::this_thread::get_id(), statuses});

        for (auto& status : mStatusesQueue.back().mStatuses) {
            EXPECT_EQ(status.mNodeID, mNodeID.c_str());

            status.mNodeID.Clear();
        }

        mCondVar.notify_one();

        return mError;
    }

    Error SetInstanceStatus(const InstanceStatus& status) override
    {
        std::lock_guard lock {mMutex};

        EXPECT_EQ(status.mNodeID, mNodeID.c_str());

        mInstanceStatuses.push_back(status);
        mInstanceStatuses.back().mNodeID.Clear();

        return mError;
    }

    // Returns the oldest list.
    Error WaitStatuses(Array<InstanceStatus>& statuses, Duration timeout)
    {
        std::unique_lock lock {mMutex};

        if (!mCondVar.wait_for(lock, std::chrono::milliseconds(timeout.Milliseconds()),
                [this]() { return !mStatusesQueue.empty(); })) {
            return ErrorEnum::eTimeout;
        }

        statuses = mStatusesQueue.front().mStatuses;
        mStatusesQueue.pop_front();

        return ErrorEnum::eNone;
    }

    // Returns the last list set from the calling thread. The lists set before it are dropped if dropPrevious is set,
    // otherwise only the lists set from the calling thread are dropped. The lists set after it by the launches running
    // in their threads are kept.
    Error PopCallerStatuses(Array<InstanceStatus>& statuses, bool dropPrevious = true)
    {
        std::lock_guard lock {mMutex};

        const auto threadID = std::this_thread::get_id();

        auto found = std::find_if(mStatusesQueue.rbegin(), mStatusesQueue.rend(),
            [&threadID](const NodeStatuses& entry) { return entry.mThreadID == threadID; });
        if (found == mStatusesQueue.rend()) {
            return ErrorEnum::eNotFound;
        }

        statuses = found->mStatuses;

        const auto               last = std::distance(mStatusesQueue.begin(), found.base());
        std::deque<NodeStatuses> kept;

        for (auto i = 0; i < static_cast<int>(mStatusesQueue.size()); i++) {
            const auto& entry = mStatusesQueue[i];

            if (i >= last || (!dropPrevious && entry.mThreadID != threadID)) {
                kept.push_back(entry);
            }
        }

        mStatusesQueue = std::move(kept);

        return ErrorEnum::eNone;
    }

    void Clear()
    {
        std::lock_guard lock {mMutex};

        mStatusesQueue.clear();
        mInstanceStatuses.clear();
    }

    std::vector<InstanceStatus> GetInstanceStatuses()
    {
        std::lock_guard lock {mMutex};

        return mInstanceStatuses;
    }

private:
    struct NodeStatuses {
        std::thread::id     mThreadID;
        InstanceStatusArray mStatuses;
    };

    std::string                 mNodeID;
    std::mutex                  mMutex;
    std::condition_variable     mCondVar;
    std::deque<NodeStatuses>    mStatusesQueue;
    std::vector<InstanceStatus> mInstanceStatuses;
    Error                       mError;
};

} // namespace aos::sm::launcher

#endif
