/*
 * Copyright (C) 2025 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef AOS_CORE_COMMON_TYPES_PROVISIONING_HPP_
#define AOS_CORE_COMMON_TYPES_PROVISIONING_HPP_

#include "common.hpp"

namespace aos {

/**
 * Deprovisioning request message.
 */
struct DeprovisioningRequest : public Protocol {
    StaticString<cIDLen>     mNodeID;
    StaticString<cSecretLen> mPassword;

    /**
     * Compares deprovisioning request.
     *
     * @param rhs object to compare with.
     * @return bool.
     */
    friend bool operator==(const DeprovisioningRequest& lhs, const DeprovisioningRequest& rhs)
    {
        return (static_cast<const Protocol&>(lhs) == rhs) && lhs.mNodeID == rhs.mNodeID
            && lhs.mPassword == rhs.mPassword;
    };

    /**
     * Compares deprovisioning request.
     *
     * @param rhs object to compare with.
     * @return bool.
     */
    friend bool operator!=(const DeprovisioningRequest& lhs, const DeprovisioningRequest& rhs)
    {
        return !(lhs == rhs);
    };
};

/**
 * Deprovisioning response message.
 */
struct DeprovisioningResponse : public Protocol {
    StaticString<cIDLen> mNodeID;
    Error                mError;

    /**
     * Compares deprovisioning response.
     *
     * @param rhs object to compare with.
     * @return bool.
     */
    friend bool operator==(const DeprovisioningResponse& lhs, const DeprovisioningResponse& rhs)
    {
        return (static_cast<const Protocol&>(lhs) == rhs) && lhs.mNodeID == rhs.mNodeID && lhs.mError == rhs.mError;
    };

    /**
     * Compares deprovisioning response.
     *
     * @param rhs object to compare with.
     * @return bool.
     */
    friend bool operator!=(const DeprovisioningResponse& lhs, const DeprovisioningResponse& rhs)
    {
        return !(lhs == rhs);
    };
};

} // namespace aos

#endif
