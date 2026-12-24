/*
 * Copyright (C) 2025 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef AOS_CORE_SM_LAUNCHER_ITF_LAUNCHER_HPP_
#define AOS_CORE_SM_LAUNCHER_ITF_LAUNCHER_HPP_

#include <core/common/types/common.hpp>
#include <core/common/types/instance.hpp>

namespace aos::sm::launcher {

/** @addtogroup sm Service Manager
 *  @{
 */

/**
 * Launcher interface.
 */
class LauncherItf {
public:
    /**
     * Destructor.
     */
    virtual ~LauncherItf() = default;

    /**
     * Runs the desired set of node instances.
     *
     * The node instances that aren't in the desired set are stopped. The new node instances statuses are set in the
     * status handler before the call returns. The instances are processed asynchronously and their further state
     * changes are reported to the status handler.
     *
     * @param instances desired set of node instances.
     * @return Error.
     */
    virtual Error RunInstances(const Array<InstanceInfo>& instances) = 0;
};

/** @}*/

} // namespace aos::sm::launcher

#endif
