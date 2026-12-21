#
# Copyright (C) 2025 EPAM Systems, Inc.
#
# SPDX-License-Identifier: Apache-2.0
#

# ######################################################################################################################
# Target name
# ######################################################################################################################

set(TARGET_NAME mocks)

# ######################################################################################################################
# Headers
# ######################################################################################################################

set(HEADERS
    alertsmock.hpp
    blobinfoprovidermock.hpp
    certprovidermock.hpp
    cloudconnectionmock.hpp
    cryptomock.hpp
    downloadermock.hpp
    fileinfoprovidermock.hpp
    fsmock.hpp
    identprovidermock.hpp
    instancestatusprovidermock.hpp
    iteminfoprovidermock.hpp
    itemstatuslistenermock.hpp
    itemstatusprovidermock.hpp
    logprovidermock.hpp
    monitoringmock.hpp
    nodehandlermock.hpp
    networkprovidermock.hpp
    nodeinfoprovidermock.hpp
    ocispecmock.hpp
    permhandlermock.hpp
    permprovidermock.hpp
    spaceallocatormock.hpp
    statushandlermock.hpp
)

# ######################################################################################################################
# Target
# ######################################################################################################################

add_module(TARGET_NAME ${TARGET_NAME} HEADERS ${HEADERS})
