/*
 * Copyright (C) 2025 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef AOS_CORE_CM_LAUNCHER_ITF_INSTANCERUNNER_HPP_
#define AOS_CORE_CM_LAUNCHER_ITF_INSTANCERUNNER_HPP_

#include <core/common/types/instance.hpp>

namespace aos::cm::launcher {

/** @addtogroup cm Communication Manager
 *  @{
 */

/**
 * Instance runner interface.
 */
class InstanceRunnerItf {
public:
    /**
     * Destructor.
     */
    virtual ~InstanceRunnerItf() = default;

    /**
     * Runs the desired set of instances on specified node.
     *
     * The call is synchronous: it returns when the node accepts the request. The node processes the instances
     * asynchronously and reports their further state changes by instance statuses.
     *
     * @param nodeID node ID.
     * @param instances desired set of node instances.
     * @param[out] statuses initial node instances statuses.
     * @return Error.
     */
    virtual Error RunInstances(
        const String& nodeID, const Array<aos::InstanceInfo>& instances, Array<InstanceStatus>& statuses)
        = 0;
};

/** @}*/

} // namespace aos::cm::launcher

#endif
