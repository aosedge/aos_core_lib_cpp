/*
 * Copyright (C) 2026 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef AOS_CORE_SM_STATUSHANDLER_ITF_SENDER_HPP_
#define AOS_CORE_SM_STATUSHANDLER_ITF_SENDER_HPP_

#include <core/common/types/instance.hpp>

namespace aos::sm::statushandler {

/** @addtogroup sm Service Manager
 *  @{
 */

/**
 * Instance status sender interface.
 */
class SenderItf {
public:
    /**
     * Destructor.
     */
    virtual ~SenderItf() = default;

    /**
     * Sends individual instance status to CM.
     *
     * @param status instance status.
     * @return Error.
     */
    virtual Error SendInstanceStatus(const InstanceStatus& status) = 0;

    /**
     * Sends all instances statuses of the node to CM.
     *
     * @param statuses node instances statuses.
     * @return Error.
     */
    virtual Error SendNodeInstancesStatuses(const Array<InstanceStatus>& statuses) = 0;
};

/** @}*/

} // namespace aos::sm::statushandler

#endif
