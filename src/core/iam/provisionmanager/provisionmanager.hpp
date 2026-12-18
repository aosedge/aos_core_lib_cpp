/*
 * Copyright (C) 2024 Renesas Electronics Corporation.
 * Copyright (C) 2024 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef AOS_CORE_IAM_PROVISIONMANAGER_PROVISIONMANAGER_HPP_
#define AOS_CORE_IAM_PROVISIONMANAGER_PROVISIONMANAGER_HPP_

#include <core/common/crypto/itf/certloader.hpp>
#include <core/common/tools/memory.hpp>

#include "itf/provisionmanager.hpp"

namespace aos::iam::provisionmanager {

/** @addtogroup iam Identification and Access Manager
 *  @{
 */

/**
 * Provision manager.
 */
class ProvisionManager : public ProvisionManagerItf {
public:
    /**
     * Initializes provision manager.
     *
     * @param callback provision manager callback.
     * @param certHandler certificate handler.
     * @param certLoader certificate loader.
     * @param allocator allocator used for temporary objects.
     * @returns Error.
     */
    Error Init(ProvisionManagerCallbackItf& callback, certhandler::CertHandlerItf& certHandler,
        crypto::CertLoaderItf& certLoader, AllocatorItf& allocator);

    /**
     * Starts provisioning.
     *
     * @param password password.
     * @returns Error.
     */
    Error StartProvisioning(const String& password) override;

    /**
     * Gets certificate types.
     *
     * @returns RetWithError<StorageIDs>.
     */
    RetWithError<StorageIDs> GetCertKeyStorageIDs() const override;

    /**
     * Creates key.
     *
     * @param storageID certificate storage ID.
     * @param subject subject.
     * @param password password.
     * @param csr certificate signing request.
     * @returns Error.
     */
    Error CreateKey(const String& storageID, const String& subject, const String& password, String& csr) override;

    /**
     * Applies certificate.
     *
     * @param storageID certificate storage ID.
     * @param pemCert certificate in PEM.
     * @param[out] certInfo certificate info.
     * @returns Error.
     */
    Error ApplyCert(const String& storageID, const String& pemCert, CertInfo& certInfo) override;

    /**
     * Updates root certificates.
     *
     * @param pemCerts root certificates in PEM format.
     * @param[out] infos result certificate information.
     * @returns Error.
     */
    Error UpdateRootCerts(const Array<StaticString<crypto::cCertPEMLen>>& pemCerts, Array<CertInfo>& infos) override;

    /**
     * Finishes provisioning. Checks System ID of the applied certificates before notifying the callback: either none
     * of the certificates contains System ID or all of them contain the same one.
     *
     * @param password password.
     * @returns Error.
     */
    Error FinishProvisioning(const String& password) override;

    /**
     * Returns System ID of the applied certificates: either none of the certificates contains System ID or all of
     * them contain the same one.
     *
     * @param[out] systemID System ID, empty if the certificates have no System ID.
     * @returns Error.
     */
    Error GetSystemID(String& systemID) const override;

    /**
     * Deprovisions.
     *
     * @param password password.
     * @returns Error.
     */
    Error Deprovision(const String& password) override;

private:
    ProvisionManagerCallbackItf* mCallback {};
    certhandler::CertHandlerItf* mCertHandler {};
    crypto::CertLoaderItf*       mCertLoader {};
    AllocatorItf*                mAllocator {};
};

/** @} */ // end of iam group

} // namespace aos::iam::provisionmanager

#endif /* AOS_PROVISIONMANAGER_HPP_ */
