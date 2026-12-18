/*
 * Copyright (C) 2023 Renesas Electronics Corporation.
 * Copyright (C) 2023 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef AOS_CORE_IAM_CERTHANDLER_ITF_HSM_HPP_
#define AOS_CORE_IAM_CERTHANDLER_ITF_HSM_HPP_

#include <core/common/crypto/itf/crypto.hpp>
#include <core/common/iamclient/itf/certprovider.hpp>
#include <core/common/tools/array.hpp>
#include <core/common/tools/memory.hpp>
#include <core/iam/config.hpp>

namespace aos::iam::certhandler {

/**
 * Max number of IAM certificates per module.
 */
constexpr auto cCertsPerModule = AOS_CONFIG_CERTHANDLER_CERTS_PER_MODULE;

static_assert(cCertsPerModule >= 2 * crypto::cMaxNumRootCerts,
    "cert module should be able to keep old and new root certificates during update");

/**
 * Platform dependent secure certificate storage.
 */
class HSMItf {
public:
    /**
     * Owns the module.
     *
     * @param password certificate password.
     * @return Error.
     */
    virtual Error SetOwner(const String& password) = 0;

    /**
     * Removes all module certificates.
     *
     * @return Error.
     */
    virtual Error Clear() = 0;

    /**
     * Generates private key.
     *
     * @param password owner password.
     * @param keyType key type.
     * @return RetWithError<SharedPtr<crypto::PrivateKeyItf>>.
     */
    virtual RetWithError<SharedPtr<crypto::PrivateKeyItf>> CreateKey(
        const String& password, const crypto::KeyType& keyType)
        = 0;

    /**
     * Applies certificate chain to a module.
     *
     * @param certChain certificate chain.
     * @param[out] certInfo info about a top certificate in a chain.
     * @param[out] password owner password.
     * @return Error.
     */
    virtual Error ApplyCert(const Array<crypto::x509::Certificate>& certChain, CertInfo& certInfo, String& password)
        = 0;

    /**
     * Adds a certificate.
     * On failure, rolls back the certificate added by this call.
     *
     * @param cert certificate to add.
     * @param password owner password.
     * @param[out] certInfo result certificate information.
     * @return Error.
     */
    virtual Error AddCert(const crypto::x509::Certificate& cert, const String& password, CertInfo& certInfo) = 0;

    /**
     * Removes certificate chain using top level certificate URL and password.
     *
     * @param certURL top level certificate URL.
     * @param password owner password.
     * @return Error.
     */
    virtual Error RemoveCert(const String& certURL, const String& password) = 0;

    /**
     * Removes private key from a module.
     *
     * @param keyURL private key URL.
     * @param password owner password.
     * @return Error.
     */
    virtual Error RemoveKey(const String& keyURL, const String& password) = 0;

    /**
     * Returns valid/invalid certificates.
     *
     * Validates cert/key pairs. Certificates or keys without a matching pair are reported as invalid.
     *
     * @param[out] invalidCerts invalid certificate URLs.
     * @param[out] invalidKeys invalid key URLs.
     * @param[out] validCerts information about valid certificates.
     * @return Error.
     **/
    virtual Error ValidateKeysCertificates(Array<StaticString<cURLLen>>& invalidCerts,
        Array<StaticString<cURLLen>>& invalidKeys, Array<CertInfo>& validCerts)
        = 0;

    /**
     * Returns every root certificate currently stored.
     *
     * Root certs have no private key, so there is no key-pair validation and no concept of an invalid
     * certificate here. Do not use ValidateKeysCertificates for root modules.
     *
     * @param[out] validCerts result certificate information.
     * @return Error.
     */
    virtual Error ValidateRootCertificates(Array<CertInfo>& validCerts) = 0;

    /**
     * Returns the value of the application data object stored in the module token.
     *
     * @param label data object label.
     * @param[out] value data object value.
     * @return Error: eNotFound if there is no such object or the token is not initialized.
     */
    virtual Error GetData(const String& label, String& value) = 0;

    /**
     * Stores the application data object in the module token: the existing object, if any, is replaced by a new one
     * with the given value.
     *
     * @param label data object label.
     * @param value data object value.
     * @return Error: eWrongState if the token is not initialized.
     */
    virtual Error SetData(const String& label, const String& value) = 0;

    /**
     * Removes the application data object from the module token. Succeeds if there is no such object or the token is
     * not initialized.
     *
     * @param label data object label.
     * @return Error.
     */
    virtual Error RemoveData(const String& label) = 0;

    /**
     * Destroys object instance.
     */
    virtual ~HSMItf() = default;
};

} // namespace aos::iam::certhandler

#endif
