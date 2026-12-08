/*
 * Copyright (C) 2023 Renesas Electronics Corporation.
 * Copyright (C) 2023 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef AOS_CORE_IAM_CERTHANDLER_CERTMODULE_HPP_
#define AOS_CORE_IAM_CERTHANDLER_CERTMODULE_HPP_

#include <core/common/tools/enum.hpp>
#include <core/common/tools/memory.hpp>
#include <core/common/tools/string.hpp>
#include <core/common/tools/time.hpp>
#include <core/common/tools/utils.hpp>

#include "itf/certhandler.hpp"
#include "itf/hsm.hpp"
#include "itf/storage.hpp"

namespace aos::iam::certhandler {

/**
 * Provides API to manage certificates of the same IAM certificate type.
 */
class CertModule {
public:
    /**
     * Initializes certificate module.
     *
     * @param allocator allocator to use for temporary objects.
     * @param storageID certificate storage ID.
     * @param config module config.
     * @param x509Provider provider of x509 certificates, csr, keys.
     * @param hsm a reference to hardware security module.
     * @param storage a reference to certificate storage.
     * @return Error.
     */
    Error Init(AllocatorItf& allocator, const String& storageID, const ModuleConfig& config,
        crypto::x509::ProviderItf& x509Provider, HSMItf& hsm, StorageItf& storage);

    /**
     * Returns IAM module certificate type.
     *
     * @return const String&.
     */
    const String& GetStorageID() const { return mStorageID; }

    /**
     * Returns information about certificate with specified issuer and serial number.
     *
     * @param issuer certificate issuer.
     * @param serial serial number.
     * @param resCert result certificate.
     * @return Error.
     */
    Error GetCertificate(const Array<uint8_t>& issuer, const Array<uint8_t>& serial, CertInfo& resCert);

    /**
     * Returns all certificates for this module.
     *
     * @param[out] infos result certificates.
     * @return Error.
     */
    Error GetCertificates(Array<CertInfo>& infos);

    /**
     * Owns the module.
     *
     * @param password certificate password.
     * @return Error.
     */
    Error SetOwner(const String& password);

    /**
     * Removes all module certificates.
     *
     * @return Error.
     */
    Error Clear();

    /**
     * Generates private key.
     *
     * @param password owner password.
     * @return RetWithError<SharedPtr<crypto::PrivateKeyItf>> .
     */
    RetWithError<SharedPtr<crypto::PrivateKeyItf>> CreateKey(const String& password);

    /**
     * Creates certificate request.
     *
     * @param subjectCommonName common name of the subject.
     * @param privKey private key.
     * @param[out] pemCSR result csr in PEM.
     * @return Error.
     */
    Error CreateCSR(const String& subjectCommonName, const crypto::PrivateKeyItf& privKey, String& pemCSR);

    /**
     * Applies certificate to a module.
     *
     * @param pemCert certificate chain in PEM format.
     * @param[out] info result certificate information.
     * @returns Error.
     */
    Error ApplyCert(const String& pemCert, CertInfo& info);

    /**
     * Updates certificates for this module (replaces the whole set).
     *
     * @param pemCerts certificates in PEM format.
     * @param password owner password.
     * @param[out] infos result certificate information.
     * @returns Error.
     */
    Error UpdateCerts(
        const Array<StaticString<crypto::cCertPEMLen>>& pemCerts, const String& password, Array<CertInfo>& infos);

    /**
     * Creates a self signed certificate.
     *
     * @param password owner password.
     * @returns Error.
     */
    Error CreateSelfSignedCert(const String& password);

    /**
     * Returns certificate module configuration.
     *
     * @return ModuleConfig.
     */
    ModuleConfig GetModuleConfig() const { return mModuleConfig; }

    /**
     * Returns the value of the application data object stored in the module HSM.
     *
     * @param label data object label.
     * @param[out] value data object value.
     * @return Error.
     */
    Error GetData(const String& label, String& value);

    /**
     * Stores the application data object in the module HSM.
     *
     * @param label data object label.
     * @param value data object value.
     * @return Error.
     */
    Error SetData(const String& label, const String& value);

    /**
     * Removes the application data object from the module HSM.
     *
     * @param label data object label.
     * @return Error.
     */
    Error RemoveData(const String& label);

private:
    static constexpr auto cDNStringLen               = AOS_CONFIG_CERTHANDLER_DN_STRING_LEN;
    static constexpr auto cValidSelfSignedCertPeriod = Years(100);

    static constexpr auto cOidExtensionExtendedKeyUsage = "2.5.29.37";
    static constexpr auto cOidExtKeyUsageServerAuth     = "1.3.6.1.5.5.7.3.1";
    static constexpr auto cOidExtKeyUsageClientAuth     = "1.3.6.1.5.5.7.3.2";

    using ModuleCertificates    = StaticArray<CertInfo, cCertsPerModule>;
    using CertificateChain      = StaticArray<crypto::x509::Certificate, crypto::cCertChainSize>;
    using SelfSignedCertificate = StaticString<crypto::cCertPEMLen>;

    static bool HasCert(const Array<CertInfo>& infos, const Array<uint8_t>& issuer, const Array<uint8_t>& serial);

    Error ValidateConfig() const;
    Error RemoveInvalidCerts(const String& password);
    Error RemoveInvalidKeys(const String& password);
    Error TrimCerts(const String& password);
    Error CheckCertChain(const Array<crypto::x509::Certificate>& chain);
    Error SyncValidCerts(const Array<CertInfo>& validCert);
    Error AddCert(const crypto::x509::Certificate& cert, const Array<CertInfo>& curCerts,
        const Array<CertInfo>& newCerts, const String& password, CertInfo& resInfo);
    Error RemoveCert(const CertInfo& info, const String& password);
    Error ParsePEMCerts(const Array<StaticString<crypto::cCertPEMLen>>& pemCerts, const Array<CertInfo>& existing,
        Array<crypto::x509::Certificate>& certs, size_t& newCertCount);

    crypto::x509::ProviderItf* mX509Provider {};
    HSMItf*                    mHSM {};
    StorageItf*                mStorage {};

    StaticString<cStorageIDLen> mStorageID;
    ModuleConfig                mModuleConfig {};

    StaticArray<StaticString<cURLLen>, cCertsPerModule> mInvalidCerts;
    StaticArray<StaticString<cURLLen>, cCertsPerModule> mInvalidKeys;

    AllocatorItf* mAllocator {};
};

} // namespace aos::iam::certhandler

#endif
