/*
 * Copyright (C) 2026 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef AOS_CORE_CM_STATUSHANDLER_ITF_STATUSHANDLER_HPP_
#define AOS_CORE_CM_STATUSHANDLER_ITF_STATUSHANDLER_HPP_

#include <core/common/types/instance.hpp>

namespace aos::cm::statushandler {

/** @addtogroup cm Communication Manager
 *  @{
 */

/**
 * CM instance status handler interface.
 */
class HandlerItf {
public:
    /**
     * Destructor.
     */
    virtual ~HandlerItf() = default;

    /**
     * Replaces the list of unassigned instances statuses: instances that don't belong to any node.
     *
     * All statuses should have empty node ID.
     *
     * @param statuses unassigned instances statuses.
     * @return Error.
     */
    virtual Error SetUnassignedInstancesStatuses(const Array<InstanceStatus>& statuses) = 0;
};

/** @}*/

} // namespace aos::cm::statushandler

#endif
