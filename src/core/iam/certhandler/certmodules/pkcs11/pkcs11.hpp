/*
 * Copyright (C) 2023 Renesas Electronics Corporation.
 * Copyright (C) 2023 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef AOS_CORE_IAM_CERTHANDLER_CERTMODULES_PKCS11_PKCS11_HPP_
#define AOS_CORE_IAM_CERTHANDLER_CERTMODULES_PKCS11_PKCS11_HPP_

#include <core/common/pkcs11/pkcs11.hpp>
#include <core/common/pkcs11/privatekey.hpp>
#include <core/common/tools/logger.hpp>
#include <core/common/tools/optional.hpp>
#include <core/common/tools/uuid.hpp>
#include <core/iam/certhandler/itf/hsm.hpp>
#include <core/iam/config.hpp>

namespace aos::iam::certhandler {

/**
 * PKCS11 configuration
 */
struct PKCS11ModuleConfig {
    /**
     * Library name.
     */
    StaticString<cFilePathLen> mLibrary;

    /**
     * Slot ID.
     */
    Optional<uint32_t> mSlotID;

    /**
     * Slot index.
     */
    Optional<int32_t> mSlotIndex;

    /**
     * Token label.
     */
    StaticString<pkcs11::cLabelLen> mTokenLabel;

    /**
     * Path to User PIN.
     */
    StaticString<cFilePathLen> mUserPINPath;

    /**
     * User ID.
     */
    uid_t mUID;

    /**
     * Group ID.
     */
    gid_t mGID;

    /**
     * Module
     */
    bool mModulePathInURL;
};

/**
 * PKCS11 implementation of HSM interface.
 */
class PKCS11Module : public HSMItf {
public:
    /**
     * Initializes module.
     *
     * @param allocator allocator to use for temporary objects.
     * @param storageID certificate storage ID.
     * @param config module configuration.
     * @param pkcs11 reference to pkcs11 library context.
     * @param cryptoProvider reference to crypto provider interface.
     * @return Error.
     */
    Error Init(AllocatorItf& allocator, const String& storageID, const PKCS11ModuleConfig& config,
        pkcs11::PKCS11Manager& pkcs11, crypto::CryptoProviderItf& cryptoProvider);

    /**
     * Owns the module.
     *
     * @param password certificate password.
     * @return Error.
     */
    Error SetOwner(const String& password) override;

    /**
     * Removes all module certificates.
     *
     * @return Error.
     */
    Error Clear() override;

    /**
     * Generates private key.
     *
     * @param password owner password.
     * @param keyType key type.
     * @return RetWithError<SharedPtr<crypto::PrivateKeyItf>>.
     */
    RetWithError<SharedPtr<crypto::PrivateKeyItf>> CreateKey(
        const String& password, const crypto::KeyType& keyType) override;

    /**
     * Applies certificate chain to a module.
     *
     * @param certChain certificate chain.
     * @param[out] certInfo info about a top certificate in a chain.
     * @param[out] password owner password.
     * @return Error.
     */
    Error ApplyCert(const Array<crypto::x509::Certificate>& certChain, CertInfo& certInfo, String& password) override;

    /**
     * Adds a certificate.
     *
     * @param cert certificate to add.
     * @param password owner password.
     * @param[out] certInfo result certificate information.
     * @return Error.
     */
    Error AddCert(const crypto::x509::Certificate& cert, const String& password, CertInfo& certInfo) override;

    /**
     * Removes certificate chain using top level certificate URL and password.
     *
     * @param certURL top level certificate URL.
     * @param password owner password.
     * @return Error.
     */
    Error RemoveCert(const String& certURL, const String& password) override;

    /**
     * Removes private key from a module.
     *
     * @param keyURL private key URL.
     * @param password owner password.
     * @return Error.
     */
    Error RemoveKey(const String& keyURL, const String& password) override;

    /**
     * Returns valid/invalid certificates.
     *
     * @param[out] invalidCerts invalid certificate URLs.
     * @param[out] invalidKeys invalid key URLs.
     * @param[out] validCerts information about valid certificates.
     * @return Error.
     */
    Error ValidateKeysCertificates(Array<StaticString<cURLLen>>& invalidCerts,
        Array<StaticString<cURLLen>>& invalidKeys, Array<CertInfo>& validCerts) override;

    /**
     * Returns every root certificate currently stored.
     *
     * @param[out] validCerts result certificate information.
     * @return Error.
     */
    Error ValidateRootCertificates(Array<CertInfo>& validCerts) override;

    /**
     * Returns the value of the application data object stored in the module token.
     *
     * @param label data object label.
     * @param[out] value data object value.
     * @return Error.
     */
    Error GetData(const String& label, String& value) override;

    /**
     * Stores the application data object in the module token: creates a new object and replaces the existing one.
     *
     * @param label data object label.
     * @param value data object value.
     * @return Error.
     */
    Error SetData(const String& label, const String& value) override;

    /**
     * Removes the application data object from the module token.
     *
     * @param label data object label.
     * @return Error.
     */
    Error RemoveData(const String& label) override;

private:
    static constexpr auto cEnvLoginType    = "CKTEEC_LOGIN_TYPE";
    static constexpr auto cTeeClientUUIDNs = "58ac9ca0-2086-4683-a1b8-ec4bc08e01b6";

    static constexpr auto cDefaultTokenLabel   = "aos";
    static constexpr auto cTeeLoginTypeLen     = AOS_CONFIG_CERTMODULE_PKCS11_TEE_LOGIN_TYPE_LEN;
    static constexpr auto cDataLen             = AOS_CONFIG_CERTMODULE_PKCS11_DATA_LEN;
    static constexpr auto cDataApplication     = "aos";
    static constexpr auto cTempDataLabelSuffix = ".new";
    static constexpr auto cRSAKeyLength        = 2048;
    static constexpr auto cECSDACurveID        = pkcs11::EllipticCurve::eP384;
    static constexpr auto cPKCS11Scheme        = "pkcs11";

    static constexpr auto cLoginTypePublic = "public";
    static constexpr auto cLoginTypeUser   = "user";
    static constexpr auto cLoginTypeGroup  = "group";

    using DERCert     = StaticArray<uint8_t, crypto::cCertDERSize>;
    using DataObjects = StaticArray<pkcs11::ObjectHandle, cCertsPerModule>;
    using DataLabel   = StaticString<pkcs11::cLabelLen>;

    struct PendingKey {
        uuid::UUID         mUUID;
        pkcs11::PrivateKey mKey;
    };

    struct SearchObject {
        Optional<pkcs11::ObjectClass>   mType;
        pkcs11::ObjectHandle            mHandle;
        StaticString<pkcs11::cLabelLen> mLabel;
        uuid::UUID                      mID;
    };

    StaticString<pkcs11::cLabelLen> GetTokenLabel() const;
    RetWithError<pkcs11::SlotID>    GetSlotID();
    RetWithError<pkcs11::SlotID>    FindSlotIDByTokenLabel(const Array<pkcs11::SlotID>& slotList);
    RetWithError<bool>              IsOwned() const;

    Error PrintInfo(pkcs11::SlotID slotID) const;

    Error GetTeeUserPIN(const String& loginType, uint32_t uid, uint32_t gid, String& userPIN);
    Error GenTeeUserPIN(const String& loginType, const String& idType, uint32_t id, String& userPIN);
    Error GetUserPin(String& pin) const;

    RetWithError<SharedPtr<pkcs11::SessionContext>> CreateSession(bool userLogin, const String& pin);
    void                                            CloseSession();

    Error FindObject(const pkcs11::SessionContext& session, const SearchObject& filter, Array<SearchObject>& dst) const;
    Error FindDataObjects(const pkcs11::SessionContext& session, const String& label, DataObjects& dst) const;
    Error GetTempDataLabel(const String& label, String& tempLabel) const;
    RetWithError<pkcs11::ObjectHandle> CreateDataObject(
        pkcs11::SessionContext& session, const String& label, const String& value) const;
    Error DestroyDataObjects(pkcs11::SessionContext& session, const String& label) const;
    Error SetDataLabel(pkcs11::SessionContext& session, pkcs11::ObjectHandle object, const String& label) const;
    Error ReadDataValue(const pkcs11::SessionContext& session, pkcs11::ObjectHandle object, String& value) const;

    Error TokenMemInfo() const;

    bool CheckCertificate(const crypto::x509::Certificate& cert, const crypto::PrivateKeyItf& key) const;

    Error CreateCertificateChain(const SharedPtr<pkcs11::SessionContext>& session, const Array<uint8_t>& id,
        const String& label, const Array<crypto::x509::Certificate>& chain);

    Error CreateURL(const String& label, const Array<uint8_t>& id, String& url);
    Error ParseURL(const String& url, String& label, Array<uint8_t>& id) const;

    Error GetValidInfo(const pkcs11::SessionContext& session, Array<SearchObject>& certs, Array<SearchObject>& privKeys,
        Array<SearchObject>& pubKeys, Array<CertInfo>& infos);
    Error GetValidRootInfo(
        const pkcs11::SessionContext& session, const Array<SearchObject>& certs, Array<CertInfo>& infos);
    SearchObject* FindObjectByID(Array<SearchObject>& array, const Array<uint8_t>& id);
    Error         GetX509Cert(
                const pkcs11::SessionContext& session, pkcs11::ObjectHandle object, crypto::x509::Certificate& cert);
    Error CreateCertInfo(const crypto::x509::Certificate& cert, const Array<uint8_t>& keyID,
        const Array<uint8_t>& certID, CertInfo& certInfo);
    Error CreateInvalidURLs(const Array<SearchObject>& objects, Array<StaticString<cURLLen>>& urls);
    void  PrintInvalidObjects(const String& objectType, const Array<SearchObject>& objects) const;

    StaticString<cStorageIDLen> mStorageID;
    PKCS11ModuleConfig          mConfig {};

    SharedPtr<pkcs11::LibraryContext> mPKCS11;
    crypto::CryptoProviderItf*        mCryptoProvider {};

    uint32_t                        mSlotID = 0;
    StaticString<pkcs11::cLabelLen> mTokenLabel;
    StaticString<cTeeLoginTypeLen>  mTeeLoginType;
    StaticString<pkcs11::cPINLen>   mUserPIN;

    AllocatorItf* mAllocator {};

    StaticArray<PendingKey, cCertsPerModule> mPendingKeys;
    SharedPtr<pkcs11::SessionContext>        mSession;
};

} // namespace aos::iam::certhandler

#endif
