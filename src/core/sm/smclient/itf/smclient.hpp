/*
 * Copyright (C) 2025 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef AOS_CORE_SM_SMCLIENT_ITF_SMCLIENT_HPP_
#define AOS_CORE_SM_SMCLIENT_ITF_SMCLIENT_HPP_

#include <core/common/alerts/itf/sender.hpp>
#include <core/common/cloudconnection/itf/cloudconnection.hpp>
#include <core/common/imagemanager/itf/blobinfoprovider.hpp>
#include <core/common/logging/itf/sender.hpp>
#include <core/common/monitoring/itf/sender.hpp>
#include <core/common/networkmanager/itf/networkprovider.hpp>
#include <core/sm/smclient/itf/connection.hpp>
#include <core/sm/statushandler/itf/sender.hpp>

namespace aos::sm::smclient {

/** @addtogroup sm Service Manager
 *  @{
 */

/**
 * SM client.
 */
class SMClientItf : public aos::alerts::SenderItf,
                    public aos::monitoring::SenderItf,
                    public aos::logging::SenderItf,
                    public statushandler::SenderItf,
                    public common::imagemanager::BlobInfoProviderItf,
                    public cloudconnection::CloudConnectionItf,
                    public aos::networkmanager::NetworkProviderItf,
                    public ConnectionItf {
public:
    /**
     * Destructor.
     */
    virtual ~SMClientItf() = default;
};

/** @}*/

} // namespace aos::sm::smclient

#endif
