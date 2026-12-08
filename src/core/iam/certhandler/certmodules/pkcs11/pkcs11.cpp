/*
 * Copyright (C) 2023 Renesas Electronics Corporation.
 * Copyright (C) 2023 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/common/crypto/cryptoutils.hpp>
#include <core/common/crypto/itf/certloader.hpp>
#include <core/common/crypto/itf/crypto.hpp>
#include <core/common/tools/fs.hpp>
#include <core/common/tools/os.hpp>
#include <core/common/tools/uuid.hpp>

#include "pkcs11.hpp"

namespace aos::iam::certhandler {

/***********************************************************************************************************************
 * Public
 **********************************************************************************************************************/

Error PKCS11Module::Init(AllocatorItf& allocator, const String& storageID, const PKCS11ModuleConfig& config,
    pkcs11::PKCS11Manager& pkcs11, crypto::CryptoProviderItf& cryptoProvider)
{
    mAllocator      = &allocator;
    mStorageID      = storageID;
    mConfig         = config;
    mCryptoProvider = &cryptoProvider;

    mPKCS11 = pkcs11.OpenLibrary(mConfig.mLibrary);
    if (!mPKCS11) {
        return AOS_ERROR_WRAP(ErrorEnum::eInvalidArgument);
    }

    auto err = os::GetEnv(cEnvLoginType, mTeeLoginType);
    if (!err.IsNone() && !err.Is(ErrorEnum::eNotFound)) {
        return AOS_ERROR_WRAP(err);
    }

    if (mConfig.mUserPINPath.IsEmpty() && mTeeLoginType.IsEmpty()) {
        return AOS_ERROR_WRAP(ErrorEnum::eInvalidArgument);
    }

    mTokenLabel = GetTokenLabel();

    Tie(mSlotID, err) = GetSlotID();
    if (!err.IsNone()) {
        return err;
    }

    bool isOwned = false;

    Tie(isOwned, err) = IsOwned();
    if (!err.IsNone()) {
        return err;
    }

    if (isOwned) {
        err = PrintInfo(mSlotID);
        if (!err.IsNone()) {
            return err;
        }

        err = GetUserPin(mUserPIN);
        if (!err.IsNone()) {
            return err;
        }
    } else {
        LOG_DBG() << "No owned token found";
    }

    return ErrorEnum::eNone;
}

Error PKCS11Module::SetOwner(const String& password)
{
    Error err;
    Tie(mSlotID, err) = GetSlotID();
    if (!err.IsNone()) {
        return err;
    }

    mPendingKeys.Clear();

    CloseSession();
    err = mPKCS11->CloseAllSessions(mSlotID);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    StaticString<pkcs11::cPINLen> userPIN;
    StaticString<pkcs11::cPINLen> soPIN;

    if (!mTeeLoginType.IsEmpty()) {
        err = GetTeeUserPIN(mTeeLoginType, mConfig.mUID, mConfig.mGID, userPIN);
        if (!err.IsNone()) {
            return err;
        }

        mUserPIN.Clear();
        soPIN.Clear();
    } else {
        err = GetUserPin(userPIN);
        if (!err.IsNone()) {
            err = pkcs11::GenPIN(*mCryptoProvider, userPIN);
            if (!err.IsNone()) {
                return err;
            }

            err = fs::WriteStringToFile(mConfig.mUserPINPath, userPIN, 0600);
            if (!err.IsNone()) {
                return AOS_ERROR_WRAP(err);
            }
        }

        mUserPIN = userPIN;
        soPIN    = password;
    }

    LOG_DBG() << "Init token: slotID=" << mSlotID << ", label=" << mTokenLabel;

    err = mPKCS11->InitToken(mSlotID, soPIN, mTokenLabel);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    SharedPtr<pkcs11::SessionContext> session;

    Tie(session, err) = CreateSession(false, soPIN);
    if (!err.IsNone()) {
        return err;
    }

    if (!mTeeLoginType.IsEmpty()) {
        LOG_DBG() << "Init PIN: pin=" << userPIN << ", session=" << static_cast<int32_t>(session->GetHandle());
    } else {
        LOG_DBG() << "Init PIN: session=" << static_cast<int32_t>(session->GetHandle());
    }

    err = session->InitPIN(userPIN);

    CloseSession();

    return AOS_ERROR_WRAP(err);
}

Error PKCS11Module::Clear()
{
    Error err;
    bool  isOwned = false;

    Tie(isOwned, err) = IsOwned();
    if (!err.IsNone()) {
        return err;
    }

    if (!isOwned) {
        return ErrorEnum::eNone;
    }

    SharedPtr<pkcs11::SessionContext> session;

    Tie(session, err) = CreateSession(true, mUserPIN);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    // certs, privKeys, pubKeys and data objects
    auto objects = MakeUnique<StaticArray<pkcs11::ObjectHandle, cCertsPerModule * 3>>(mAllocator);
    if (!objects) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    // Only handles are needed: FindObject can't be used here as data objects have no CKA_ID attribute.
    CK_BBOOL                                token = CK_TRUE;
    StaticArray<pkcs11::ObjectAttribute, 1> templ;

    (void)templ.EmplaceBack(CKA_TOKEN, Array<uint8_t>(&token, sizeof(token)));

    err = session->FindObjects(templ, *objects);
    if (err.IsNone()) {
        for (const auto object : *objects) {
            LOG_DBG() << "Destroy object: " << static_cast<int32_t>(object);

            auto destroyErr = session->DestroyObject(object);
            if (!destroyErr.IsNone()) {
                err = AOS_ERROR_WRAP(destroyErr);
                LOG_ERR() << "Can't delete object: handle=" << static_cast<int32_t>(object);
            }
        }
    }

    CloseSession();

    if (!err.IsNone() && !err.Is(ErrorEnum::eNotFound)) {
        return err;
    }

    return ErrorEnum::eNone;
}

RetWithError<SharedPtr<crypto::PrivateKeyItf>> PKCS11Module::CreateKey(
    const String& password, const crypto::KeyType& keyType)
{
    (void)password;

    PKCS11Module::PendingKey pendingKey;
    Error                    err;
    Tie(pendingKey.mUUID, err) = mCryptoProvider->CreateUUIDv4();
    if (!err.IsNone()) {
        return {nullptr, AOS_ERROR_WRAP(err)};
    }

    SharedPtr<pkcs11::SessionContext> session;

    Tie(session, err) = CreateSession(true, mUserPIN);
    if (!err.IsNone()) {
        return {nullptr, AOS_ERROR_WRAP(err)};
    }

    switch (keyType.GetValue()) {
    case crypto::KeyTypeEnum::eRSA:
        Tie(pendingKey.mKey, err) = pkcs11::Utils(*mAllocator, session, *mCryptoProvider)
                                        .GenerateRSAKeyPairWithLabel(pendingKey.mUUID, mStorageID, cRSAKeyLength);
        if (!err.IsNone()) {
            return {nullptr, AOS_ERROR_WRAP(err)};
        }
        break;

    case crypto::KeyTypeEnum::eECDSA:
        Tie(pendingKey.mKey, err) = pkcs11::Utils(*mAllocator, session, *mCryptoProvider)
                                        .GenerateECDSAKeyPairWithLabel(pendingKey.mUUID, mStorageID, cECSDACurveID);
        if (!err.IsNone()) {
            return {nullptr, AOS_ERROR_WRAP(err)};
        }
        break;

    default:
        LOG_ERR() << "Unsupported algorithm: storageID=" << mStorageID << ", keyType=" << keyType
                  << ", only RSA and ECDSA (secp384r1) are supported";

        return {nullptr, AOS_ERROR_WRAP(ErrorEnum::eNotSupported)};
    }

    err = TokenMemInfo();
    if (!err.IsNone()) {
        (void)pkcs11::Utils(*mAllocator, session, *mCryptoProvider).DeletePrivateKey(pendingKey.mKey);
        return {nullptr, err};
    }

    if (mPendingKeys.Size() == mPendingKeys.MaxSize()) {
        LOG_WRN() << "Max pending keys reached: Remove old: storageID=" << mStorageID;

        auto oldKey = mPendingKeys.Front().mKey;

        err = pkcs11::Utils(*mAllocator, session, *mCryptoProvider).DeletePrivateKey(oldKey);
        if (!err.IsNone()) {
            LOG_ERR() << "Can't delete pending key: err=" << err;
        }

        (void)mPendingKeys.Erase(mPendingKeys.begin());
    }

    (void)mPendingKeys.PushBack(pendingKey);

    return {pendingKey.mKey.GetPrivKey(), ErrorEnum::eNone};
}

Error PKCS11Module::ApplyCert(const Array<crypto::x509::Certificate>& certChain, CertInfo& certInfo, String& password)
{
    (void)password;

    Error                             err;
    SharedPtr<pkcs11::SessionContext> session;

    Tie(session, err) = CreateSession(true, mUserPIN);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    Optional<PendingKey> curKey;

    for (auto it = mPendingKeys.begin(); it != mPendingKeys.end(); ++it) {
        if (CheckCertificate(certChain[0], *it->mKey.GetPrivKey())) {
            curKey.SetValue(*it);
            (void)mPendingKeys.Erase(it);

            break;
        }
    }

    if (!curKey.HasValue()) {
        LOG_ERR() << "No corresponding key found";
        return AOS_ERROR_WRAP(ErrorEnum::eNotFound);
    }

    err = CreateCertificateChain(session, curKey.GetValue().mUUID, mStorageID, certChain);
    if (!err.IsNone()) {
        return err;
    }

    err = CreateURL(mStorageID, curKey.GetValue().mUUID, certInfo.mCertURL);
    if (!err.IsNone()) {
        return err;
    }

    certInfo.mKeyURL   = certInfo.mCertURL;
    certInfo.mIssuer   = certChain[0].mIssuer;
    certInfo.mNotAfter = certChain[0].mNotAfter;
    certInfo.mSerial   = certChain[0].mSerial;

    LOG_DBG() << "Certificate applied: cert=" << certInfo;

    return ErrorEnum::eNone;
}

Error PKCS11Module::AddCert(const crypto::x509::Certificate& cert, const String& password, CertInfo& certInfo)
{
    (void)password;

    Error                             err = ErrorEnum::eNone;
    SharedPtr<pkcs11::SessionContext> session;

    Tie(session, err) = CreateSession(true, mUserPIN);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    auto utils = pkcs11::Utils(*mAllocator, session, *mCryptoProvider);

    uuid::UUID uuid;

    Tie(uuid, err) = mCryptoProvider->CreateUUIDv4();
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto importErr = utils.ImportCertificate(uuid, mStorageID, cert); !importErr.IsNone()) {
        return AOS_ERROR_WRAP(importErr);
    }

    // Deletes the just-imported certificate unless Release() is called once certInfo is fully populated.
    auto releaseCert
        = DeferRelease(&uuid, [this, &utils](const uuid::UUID* id) { (void)utils.DeleteCertificate(*id, mStorageID); });

    certInfo.mIssuer   = cert.mIssuer;
    certInfo.mNotAfter = cert.mNotAfter;
    certInfo.mSerial   = cert.mSerial;

    if (auto urlErr = CreateURL(mStorageID, uuid, certInfo.mCertURL); !urlErr.IsNone()) {
        return AOS_ERROR_WRAP(urlErr);
    }

    (void)releaseCert.Release();

    return ErrorEnum::eNone;
}

Error PKCS11Module::RemoveCert(const String& certURL, const String& password)
{
    (void)password;

    Error                             err;
    SharedPtr<pkcs11::SessionContext> session;

    Tie(session, err) = CreateSession(true, mUserPIN);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    StaticString<pkcs11::cLabelLen> label;
    uuid::UUID                      id;

    err = ParseURL(certURL, label, id);
    if (!err.IsNone()) {
        return err;
    }

    return pkcs11::Utils(*mAllocator, session, *mCryptoProvider).DeleteCertificate(id, label);
}

Error PKCS11Module::RemoveKey(const String& keyURL, const String& password)
{
    (void)password;

    Error                             err;
    SharedPtr<pkcs11::SessionContext> session;

    Tie(session, err) = CreateSession(true, mUserPIN);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    StaticString<pkcs11::cLabelLen> label;
    uuid::UUID                      id;

    err = ParseURL(keyURL, label, id);
    if (!err.IsNone()) {
        return err;
    }

    const auto privKey = pkcs11::Utils(*mAllocator, session, *mCryptoProvider).FindPrivateKey(id, label);
    if (!privKey.mError.IsNone()) {
        return AOS_ERROR_WRAP(privKey.mError);
    }

    err = pkcs11::Utils(*mAllocator, session, *mCryptoProvider).DeletePrivateKey(privKey.mValue);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error PKCS11Module::ValidateKeysCertificates(
    Array<StaticString<cURLLen>>& invalidCerts, Array<StaticString<cURLLen>>& invalidKeys, Array<CertInfo>& validCerts)
{
    Error                             err;
    bool                              isOwned = false;
    SharedPtr<pkcs11::SessionContext> session;

    LOG_DBG() << "Validate certificates" << Log::Field("storageID", mStorageID);

    Tie(isOwned, err) = IsOwned();
    if (!err.IsNone() || !isOwned) {
        return err;
    }

    Tie(session, err) = CreateSession(true, mUserPIN);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    // search token objects
    auto certificates = MakeUnique<StaticArray<SearchObject, cCertsPerModule>>(mAllocator);
    auto privKeys     = MakeUnique<StaticArray<SearchObject, cCertsPerModule>>(mAllocator);
    auto pubKeys      = MakeUnique<StaticArray<SearchObject, cCertsPerModule>>(mAllocator);

    if (!certificates || !privKeys || !pubKeys) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    SearchObject filter;

    filter.mLabel = mStorageID;
    filter.mType  = CKO_CERTIFICATE;

    err = FindObject(*session, filter, *certificates);
    if (!err.IsNone() && !err.Is(ErrorEnum::eNotFound)) {
        return err;
    }

    filter.mType = CKO_PRIVATE_KEY;

    err = FindObject(*session, filter, *privKeys);
    if (!err.IsNone() && !err.Is(ErrorEnum::eNotFound)) {
        return err;
    }

    filter.mType = CKO_PUBLIC_KEY;

    err = FindObject(*session, filter, *pubKeys);
    if (!err.IsNone() && !err.Is(ErrorEnum::eNotFound)) {
        return err;
    }

    // generate valid info
    err = GetValidInfo(*session, *certificates, *privKeys, *pubKeys, validCerts);
    if (!err.IsNone()) {
        return err;
    }

    PrintInvalidObjects("certificate", *certificates);
    PrintInvalidObjects("public key", *pubKeys);
    PrintInvalidObjects("private key", *privKeys);

    // create urls for invalid objects
    err = CreateInvalidURLs(*certificates, invalidCerts);
    if (!err.IsNone()) {
        return err;
    }

    // Return either private or public keys, otherwise we will have the same URLs in the list
    // Currently removing key-pairs is supported only. Priv/Pub keys without pair can't be deleted from the storage.
    return CreateInvalidURLs(*pubKeys, invalidKeys);
}

Error PKCS11Module::ValidateRootCertificates(Array<CertInfo>& validCerts)
{
    Error                             err     = ErrorEnum::eNone;
    bool                              isOwned = false;
    SharedPtr<pkcs11::SessionContext> session;

    LOG_DBG() << "Validate root certificates" << Log::Field("storageID", mStorageID);

    Tie(isOwned, err) = IsOwned();
    if (!err.IsNone() || !isOwned) {
        return err;
    }

    Tie(session, err) = CreateSession(true, mUserPIN);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    StaticArray<SearchObject, crypto::cMaxNumRootCerts> certificates;

    SearchObject filter;

    filter.mLabel = mStorageID;
    filter.mType  = CKO_CERTIFICATE;

    err = FindObject(*session, filter, certificates);
    if (!err.IsNone() && !err.Is(ErrorEnum::eNotFound)) {
        return err;
    }

    // Root certs have no private key to pair against: every certificate found is valid as-is.
    return GetValidRootInfo(*session, certificates, validCerts);
}

Error PKCS11Module::GetData(const String& label, String& value)
{
    Error     err;
    bool      isOwned = false;
    DataLabel tempLabel;

    LOG_DBG() << "Get data" << Log::Field("storageID", mStorageID) << Log::Field("label", label);

    if (err = GetTempDataLabel(label, tempLabel); !err.IsNone()) {
        return err;
    }

    Tie(isOwned, err) = IsOwned();
    if (!err.IsNone()) {
        return err;
    }

    if (!isOwned) {
        return AOS_ERROR_WRAP(Error(ErrorEnum::eNotFound, "token is not initialized"));
    }

    SharedPtr<pkcs11::SessionContext> session;

    Tie(session, err) = CreateSession(true, mUserPIN);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    DataObjects objects;

    if (err = FindDataObjects(*session, label, objects); !err.IsNone()) {
        return err;
    }

    if (objects.Size() > 1) {
        return AOS_ERROR_WRAP(Error(ErrorEnum::eFailed, "duplicate data objects"));
    }

    if (objects.IsEmpty()) {
        // SetData was interrupted after the old object was destroyed: adopt the new object.
        if (err = FindDataObjects(*session, tempLabel, objects); !err.IsNone()) {
            return err;
        }

        if (objects.IsEmpty()) {
            return AOS_ERROR_WRAP(ErrorEnum::eNotFound);
        }

        if (objects.Size() > 1) {
            return AOS_ERROR_WRAP(Error(ErrorEnum::eFailed, "duplicate data objects"));
        }

        LOG_WRN() << "Adopt temporary data object" << Log::Field("storageID", mStorageID) << Log::Field("label", label);

        if (err = SetDataLabel(*session, objects[0], label); !err.IsNone()) {
            return err;
        }
    }

    return ReadDataValue(*session, objects[0], value);
}

Error PKCS11Module::SetData(const String& label, const String& value)
{
    Error     err;
    bool      isOwned = false;
    DataLabel tempLabel;

    LOG_DBG() << "Set data" << Log::Field("storageID", mStorageID) << Log::Field("label", label);

    if (value.Size() > cDataLen) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    if (err = GetTempDataLabel(label, tempLabel); !err.IsNone()) {
        return err;
    }

    Tie(isOwned, err) = IsOwned();
    if (!err.IsNone()) {
        return err;
    }

    if (!isOwned) {
        return AOS_ERROR_WRAP(Error(ErrorEnum::eWrongState, "token is not initialized"));
    }

    SharedPtr<pkcs11::SessionContext> session;

    Tie(session, err) = CreateSession(true, mUserPIN);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    // PKCS#11 allows a token to reject changing CKA_VALUE of a data object (SoftHSM returns CKR_ATTRIBUTE_READ_ONLY),
    // so the value is replaced by create/destroy/relabel, which keeps either the old or the new value if the
    // operation is interrupted.
    if (err = DestroyDataObjects(*session, tempLabel); !err.IsNone()) {
        return err;
    }

    pkcs11::ObjectHandle newObject {};

    Tie(newObject, err) = CreateDataObject(*session, tempLabel, value);
    if (!err.IsNone()) {
        return err;
    }

    if (err = DestroyDataObjects(*session, label); !err.IsNone()) {
        return err;
    }

    return SetDataLabel(*session, newObject, label);
}

Error PKCS11Module::RemoveData(const String& label)
{
    Error     err;
    bool      isOwned = false;
    DataLabel tempLabel;

    LOG_DBG() << "Remove data" << Log::Field("storageID", mStorageID) << Log::Field("label", label);

    if (err = GetTempDataLabel(label, tempLabel); !err.IsNone()) {
        return err;
    }

    Tie(isOwned, err) = IsOwned();
    if (!err.IsNone()) {
        return err;
    }

    if (!isOwned) {
        return ErrorEnum::eNone;
    }

    SharedPtr<pkcs11::SessionContext> session;

    Tie(session, err) = CreateSession(true, mUserPIN);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (err = DestroyDataObjects(*session, label); !err.IsNone()) {
        return err;
    }

    return DestroyDataObjects(*session, tempLabel);
}

/***********************************************************************************************************************
 * Private
 **********************************************************************************************************************/

StaticString<pkcs11::cLabelLen> PKCS11Module::GetTokenLabel() const
{
    return mConfig.mTokenLabel.IsEmpty() ? cDefaultTokenLabel : mConfig.mTokenLabel;
}

RetWithError<pkcs11::SlotID> PKCS11Module::GetSlotID()
{
    if (const int32_t paramCount = static_cast<int32_t>(mConfig.mSlotID.HasValue())
            + static_cast<int32_t>(mConfig.mSlotIndex.HasValue())
            + static_cast<int32_t>(!mConfig.mTokenLabel.IsEmpty());
        paramCount > 1) {
        LOG_ERR()
            << "Only one parameter for slot identification should be specified (slotID or slotIndex or tokenLabel)";

        return {0, AOS_ERROR_WRAP(ErrorEnum::eInvalidArgument)};
    }

    if (mConfig.mSlotID.HasValue()) {
        return {mConfig.mSlotID.GetValue(), ErrorEnum::eNone};
    }

    StaticArray<pkcs11::SlotID, pkcs11::cSlotListSize> slotList;

    if (auto err = mPKCS11->GetSlotList(false, slotList); !err.IsNone()) {
        return {0, AOS_ERROR_WRAP(err)};
    }

    if (mConfig.mSlotIndex.HasValue()) {
        const auto& slotIndex = mConfig.mSlotIndex.GetValue();
        if (static_cast<size_t>(slotIndex) >= slotList.Size() || slotIndex < 0) {
            LOG_ERR() << "Invalid slot: index=" << slotIndex;

            return {0, AOS_ERROR_WRAP(ErrorEnum::eInvalidArgument)};
        }

        return {slotList[slotIndex], ErrorEnum::eNone};
    }

    return FindSlotIDByTokenLabel(slotList);
}

RetWithError<pkcs11::SlotID> PKCS11Module::FindSlotIDByTokenLabel(const Array<pkcs11::SlotID>& slotList)
{
    // Find free(not initialized) token by label.
    pkcs11::SlotInfo   slotInfo;
    Optional<uint32_t> freeSlotID;

    for (const auto slotID : slotList) {
        if (auto err = mPKCS11->GetSlotInfo(slotID, slotInfo); !err.IsNone()) {
            return {0, AOS_ERROR_WRAP(err)};
        }

        if ((slotInfo.mFlags & CKF_TOKEN_PRESENT) == 0) {
            continue;
        }

        auto tokenInfo = MakeUnique<pkcs11::TokenInfo>(mAllocator);
        if (!tokenInfo) {
            return {0, AOS_ERROR_WRAP(ErrorEnum::eNoMemory)};
        }

        if (auto err = mPKCS11->GetTokenInfo(slotID, *tokenInfo); !err.IsNone()) {
            return {0, AOS_ERROR_WRAP(err)};
        }

        if (tokenInfo->mLabel == mTokenLabel) {
            return {slotID, ErrorEnum::eNone};
        }

        if ((tokenInfo->mFlags & CKF_TOKEN_INITIALIZED) == 0 && !freeSlotID.HasValue()) {
            freeSlotID.SetValue(static_cast<uint32_t>(slotID));
        }
    }

    if (freeSlotID.HasValue()) {
        return {freeSlotID.GetValue(), ErrorEnum::eNone};
    }

    LOG_ERR() << "No suitable slot found";

    return {0, AOS_ERROR_WRAP(ErrorEnum::eNotFound)};
}

RetWithError<bool> PKCS11Module::IsOwned() const
{
    auto tokenInfo = MakeUnique<pkcs11::TokenInfo>(mAllocator);
    if (!tokenInfo) {
        return {false, AOS_ERROR_WRAP(ErrorEnum::eNoMemory)};
    }

    if (auto err = mPKCS11->GetTokenInfo(mSlotID, *tokenInfo); !err.IsNone()) {
        return {false, AOS_ERROR_WRAP(err)};
    }

    const bool isOwned = (tokenInfo->mFlags & CKF_TOKEN_INITIALIZED) != 0;

    return {isOwned, ErrorEnum::eNone};
}

Error PKCS11Module::PrintInfo(pkcs11::SlotID slotID) const
{
    pkcs11::LibInfo   libInfo;
    pkcs11::SlotInfo  slotInfo;
    pkcs11::TokenInfo tokenInfo;

    auto err = mPKCS11->GetLibInfo(libInfo);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    LOG_DBG() << "Library=" << mConfig.mLibrary << ", info=" << libInfo;

    err = mPKCS11->GetSlotInfo(slotID, slotInfo);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    LOG_DBG() << "SlotID=" << static_cast<int32_t>(slotID) << ", slotInfo=" << slotInfo;

    err = mPKCS11->GetTokenInfo(slotID, tokenInfo);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    LOG_DBG() << "SlotID=" << static_cast<int32_t>(slotID) << ", tokenInfo=" << tokenInfo;

    return ErrorEnum::eNone;
}

Error PKCS11Module::GetTeeUserPIN(const String& loginType, uint32_t uid, uint32_t gid, String& userPIN)
{
    if (loginType == cLoginTypePublic) {
        userPIN = loginType;
        return ErrorEnum::eNone;
    }

    if (loginType == cLoginTypeUser) {
        return GenTeeUserPIN(cLoginTypeUser, "uid", uid, userPIN);
    }

    if (loginType == cLoginTypeGroup) {
        return GenTeeUserPIN(cLoginTypeGroup, "gid", gid, userPIN);
    }

    LOG_ERR() << "Wrong TEE login: type=" << loginType;

    return AOS_ERROR_WRAP(ErrorEnum::eInvalidArgument);
}

Error PKCS11Module::GenTeeUserPIN(const String& loginType, const String& idType, uint32_t id, String& userPIN)
{
    StaticString<pkcs11::cPINLen> userID;
    uuid::UUID                    teeSpace;
    uuid::UUID                    userSHA1;
    Error                         err;
    Tie(teeSpace, err) = uuid::StringToUUID(cTeeClientUUIDNs);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    err = userID.Format("%s=%d", idType.CStr(), id);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    Tie(userSHA1, err) = mCryptoProvider->CreateUUIDv5(teeSpace, userID.AsByteArray());
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    err = userPIN.Format("%s:%s", loginType.CStr(), uuid::UUIDToString(userSHA1).CStr());
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
};

Error PKCS11Module::GetUserPin(String& pin) const
{
    if (!mTeeLoginType.IsEmpty()) {
        pin.Clear();
        return ErrorEnum::eNone;
    }

    if (auto err = fs::ReadFileToString(mConfig.mUserPINPath, pin); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

RetWithError<SharedPtr<pkcs11::SessionContext>> PKCS11Module::CreateSession(bool userLogin, const String& pin)
{
    Error err;
    if (!mSession) {
        Tie(mSession, err) = mPKCS11->OpenSession(mSlotID, CKF_RW_SESSION | CKF_SERIAL_SESSION);
        if (!err.IsNone()) {
            return {nullptr, AOS_ERROR_WRAP(err)};
        }
    }

    LOG_DBG() << "Create session: session=" << static_cast<int32_t>(mSession->GetHandle()) << ", slotID=" << mSlotID;

    auto sessionInfo = MakeShared<pkcs11::SessionInfo>(mAllocator);
    if (!sessionInfo) {
        return {nullptr, AOS_ERROR_WRAP(ErrorEnum::eNoMemory)};
    }

    err = mSession->GetSessionInfo(*sessionInfo);
    if (!err.IsNone()) {
        return {nullptr, AOS_ERROR_WRAP(err)};
    }

    const bool isUserLoggedIn
        = sessionInfo->state == CKS_RO_USER_FUNCTIONS || sessionInfo->state == CKS_RW_USER_FUNCTIONS;
    const bool isSOLoggedIn = sessionInfo->state == CKS_RW_SO_FUNCTIONS;

    if ((userLogin && isSOLoggedIn) || (!userLogin && isUserLoggedIn)) {
        err = mSession->Logout();
        if (!err.IsNone()) {
            return {nullptr, AOS_ERROR_WRAP(err)};
        }
    }

    if (userLogin && !isUserLoggedIn) {
        LOG_DBG() << "User login: session=" << static_cast<int32_t>(mSession->GetHandle()) << ", slotID=" << mSlotID;

        return {mSession, AOS_ERROR_WRAP(mSession->Login(CKU_USER, mUserPIN))};
    }

    if (!userLogin && !isSOLoggedIn) {
        LOG_DBG() << "SO login: session=" << static_cast<int32_t>(mSession->GetHandle()) << ", slotID=" << mSlotID;

        return {mSession, AOS_ERROR_WRAP(mSession->Login(CKU_SO, pin))};
    }

    return {mSession, ErrorEnum::eNone};
}

void PKCS11Module::CloseSession()
{
    mSession.Reset();
    mPKCS11->ClearSessions();
}

Error PKCS11Module::FindObject(
    const pkcs11::SessionContext& session, const SearchObject& filter, Array<SearchObject>& dst) const
{
    static constexpr auto cSearchObjAttrCount = 4;

    // create search template
    CK_BBOOL token = CK_TRUE;

    StaticArray<pkcs11::ObjectAttribute, cSearchObjAttrCount> templ;

    (void)templ.EmplaceBack(CKA_TOKEN, Array<uint8_t>(&token, sizeof(token)));

    if (!filter.mID.IsEmpty()) {
        (void)templ.EmplaceBack(CKA_ID, filter.mID);
    }

    if (!filter.mLabel.IsEmpty()) {
        const auto labelPtr = reinterpret_cast<const uint8_t*>(filter.mLabel.Get());

        (void)templ.EmplaceBack(CKA_LABEL, Array<uint8_t>(labelPtr, filter.mLabel.Size()));
    }

    if (filter.mType.HasValue()) {
        const auto classPtr = reinterpret_cast<const uint8_t*>(&filter.mType.GetValue());

        (void)templ.EmplaceBack(CKA_CLASS, Array<uint8_t>(classPtr, sizeof(pkcs11::ObjectClass)));
    }

    // search object handles
    StaticArray<pkcs11::ObjectHandle, cCertsPerModule * 3> objects; // certs, privKeys, pubKeys

    auto err = session.FindObjects(templ, objects);
    if (!err.IsNone() && !err.Is(ErrorEnum::eNotFound)) {
        return AOS_ERROR_WRAP(err);
    }

    // retrieve attributes(id & label) and add search objects
    StaticArray<pkcs11::AttributeType, cSearchObjAttrCount> searchAttrTypes;

    (void)searchAttrTypes.PushBack(CKA_ID);
    (void)searchAttrTypes.PushBack(CKA_LABEL);

    for (const auto& object : objects) {
        err = dst.EmplaceBack();
        if (!err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }

        auto& searchObject = dst.Back();

        searchObject.mType   = filter.mType;
        searchObject.mHandle = object;
        (void)searchObject.mID.Resize(searchObject.mID.MaxSize());

        StaticArray<Array<uint8_t>, cSearchObjAttrCount> searchAttrValues;
        StaticArray<uint8_t, pkcs11::cLabelLen>          label;

        (void)searchAttrValues.PushBack(searchObject.mID);
        (void)searchAttrValues.PushBack(label);

        err = session.GetAttributeValues(object, searchAttrTypes, searchAttrValues);
        if (!err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }

        (void)searchObject.mID.Resize(searchAttrValues[0].Size());

        err = pkcs11::Utils::ConvertPKCS11String(searchAttrValues[1], searchObject.mLabel);
        if (!err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    }

    return ErrorEnum::eNone;
}

Error PKCS11Module::FindDataObjects(const pkcs11::SessionContext& session, const String& label, DataObjects& dst) const
{
    pkcs11::ObjectClass dataClass = CKO_DATA;
    CK_BBOOL            token     = CK_TRUE;
    const String        application(cDataApplication);

    StaticArray<pkcs11::ObjectAttribute, 4> templ;

    (void)templ.EmplaceBack(CKA_CLASS, Array<uint8_t>(reinterpret_cast<uint8_t*>(&dataClass), sizeof(dataClass)));
    (void)templ.EmplaceBack(CKA_TOKEN, Array<uint8_t>(&token, sizeof(token)));
    (void)templ.EmplaceBack(CKA_APPLICATION, application.AsByteArray());
    (void)templ.EmplaceBack(CKA_LABEL, label.AsByteArray());

    if (auto err = session.FindObjects(templ, dst); !err.IsNone() && !err.Is(ErrorEnum::eNotFound)) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error PKCS11Module::GetTempDataLabel(const String& label, String& tempLabel) const
{
    if (auto err = tempLabel.Assign(label); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    const String suffix(cTempDataLabelSuffix);

    if (auto err = tempLabel.Insert(tempLabel.end(), suffix.begin(), suffix.end()); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

RetWithError<pkcs11::ObjectHandle> PKCS11Module::CreateDataObject(
    pkcs11::SessionContext& session, const String& label, const String& value) const
{
    pkcs11::ObjectClass dataClass = CKO_DATA;
    CK_BBOOL            isTrue    = CK_TRUE;
    const String        application(cDataApplication);

    StaticArray<pkcs11::ObjectAttribute, 6> templ;

    (void)templ.EmplaceBack(CKA_CLASS, Array<uint8_t>(reinterpret_cast<uint8_t*>(&dataClass), sizeof(dataClass)));
    (void)templ.EmplaceBack(CKA_TOKEN, Array<uint8_t>(&isTrue, sizeof(isTrue)));
    (void)templ.EmplaceBack(CKA_PRIVATE, Array<uint8_t>(&isTrue, sizeof(isTrue)));
    (void)templ.EmplaceBack(CKA_APPLICATION, application.AsByteArray());
    (void)templ.EmplaceBack(CKA_LABEL, label.AsByteArray());
    (void)templ.EmplaceBack(CKA_VALUE, value.AsByteArray());

    auto [object, err] = session.CreateObject(templ);
    if (!err.IsNone()) {
        return {object, AOS_ERROR_WRAP(err)};
    }

    return object;
}

Error PKCS11Module::DestroyDataObjects(pkcs11::SessionContext& session, const String& label) const
{
    DataObjects objects;

    if (auto err = FindDataObjects(session, label, objects); !err.IsNone()) {
        return err;
    }

    for (const auto object : objects) {
        if (auto err = session.DestroyObject(object); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    }

    return ErrorEnum::eNone;
}

Error PKCS11Module::SetDataLabel(
    pkcs11::SessionContext& session, pkcs11::ObjectHandle object, const String& label) const
{
    StaticArray<pkcs11::ObjectAttribute, 1> attributes;

    (void)attributes.EmplaceBack(CKA_LABEL, label.AsByteArray());

    if (auto err = session.SetAttributeValues(object, attributes); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error PKCS11Module::ReadDataValue(
    const pkcs11::SessionContext& session, pkcs11::ObjectHandle object, String& value) const
{
    StaticArray<uint8_t, cDataLen>        buffer;
    StaticArray<pkcs11::AttributeType, 1> types;
    StaticArray<Array<uint8_t>, 1>        values;

    (void)buffer.Resize(buffer.MaxSize());
    (void)types.PushBack(CKA_VALUE);
    (void)values.PushBack(buffer);

    if (auto err = session.GetAttributeValues(object, types, values); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    const auto* data = reinterpret_cast<const char*>(values[0].Get());

    value.Clear();

    if (auto err = value.Insert(value.begin(), data, data + values[0].Size()); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error PKCS11Module::TokenMemInfo() const
{
    pkcs11::TokenInfo info;

    if (auto err = mPKCS11->GetTokenInfo(mSlotID, info); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    LOG_DBG() << "Token mem info: publicMemory="
              << static_cast<int32_t>(info.mTotalPublicMemory - info.mFreePublicMemory) << "/"
              << static_cast<int32_t>(info.mTotalPublicMemory)
              << ", privateMemory=" << static_cast<int32_t>(info.mTotalPrivateMemory - info.mFreePrivateMemory) << "/"
              << static_cast<int32_t>(info.mTotalPrivateMemory);

    return ErrorEnum::eNone;
}

bool PKCS11Module::CheckCertificate(const crypto::x509::Certificate& cert, const crypto::PrivateKeyItf& key) const
{
    return GetBase<crypto::PublicKeyItf>(cert.mPublicKey).IsEqual(key.GetPublic());
}

Error PKCS11Module::CreateCertificateChain(const SharedPtr<pkcs11::SessionContext>& session, const Array<uint8_t>& id,
    const String& label, const Array<crypto::x509::Certificate>& chain)
{
    auto utils = pkcs11::Utils(*mAllocator, session, *mCryptoProvider);

    LOG_DBG() << "Import certificate with id: " << aos::uuid::UUIDToString(id);
    auto err = utils.ImportCertificate(id, label, chain[0]);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    for (size_t i = 1; i < chain.Size(); i++) {
        if (auto validateErr = crypto::ValidateCACert(chain[i]); !validateErr.IsNone()) {
            return AOS_ERROR_WRAP(validateErr);
        }

        bool hasCertificate = false;

        Tie(hasCertificate, err) = utils.HasCertificate(chain[i].mIssuer, chain[i].mSerial);
        if (!err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }

        if (hasCertificate) {
            continue;
        }

        uuid::UUID uuid;

        Tie(uuid, err) = mCryptoProvider->CreateUUIDv4();
        if (!err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }

        LOG_DBG() << "Import root certificate with id: " << aos::uuid::UUIDToString(uuid);

        err = utils.ImportCertificate(uuid, "", chain[i]);
        if (!err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    }

    return ErrorEnum::eNone;
}

Error PKCS11Module::CreateURL(const String& label, const Array<uint8_t>& id, String& url)
{
    const auto AddParam = [](const aos::String& name, const aos::String& param, bool opaque, String& paramList) {
        if (!paramList.IsEmpty()) {
            (void)paramList.Append(opaque ? ";" : "&");
        }

        (void)paramList.Append(name).Append("=").Append(param);
    };

    auto opaque = MakeUnique<StaticString<cURLLen>>(mAllocator);
    if (!opaque) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    auto query = MakeUnique<StaticString<cURLLen>>(mAllocator);
    if (!query) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    // create opaque part of url
    AddParam("token", mTokenLabel.CStr(), true, *opaque);

    if (!label.IsEmpty()) {
        AddParam("object", label.CStr(), true, *opaque);
    }

    if (!id.IsEmpty()) {
        StaticString<pkcs11::cIDStrLen> idStr;

        if (auto err = crypto::EncodePKCS11ID(id, idStr); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }

        AddParam("id", idStr, true, *opaque);
    }

    // create query part of url
    if (mConfig.mModulePathInURL) {
        AddParam("module-path", mConfig.mLibrary.CStr(), false, *query);
    }

    if (!mUserPIN.IsEmpty()) {
        AddParam("pin-source", mConfig.mUserPINPath, false, *query);
    }

    // combine opaque & query parts of url
    if (auto err = url.Format("%s:%s?%s", cPKCS11Scheme, opaque->CStr(), query->CStr()); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error PKCS11Module::ParseURL(const String& url, String& label, Array<uint8_t>& id) const
{
    StaticString<cFilePathLen>      library;
    StaticString<pkcs11::cLabelLen> token;
    StaticString<pkcs11::cPINLen>   userPIN;

    if (auto err = crypto::ParsePKCS11URL(url, library, token, label, id, userPIN); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error PKCS11Module::GetValidInfo(const pkcs11::SessionContext& session, Array<SearchObject>& certs,
    Array<SearchObject>& privKeys, Array<SearchObject>& pubKeys, Array<CertInfo>& infos)
{
    for (auto privKey = privKeys.begin(); privKey != privKeys.end();) {
        LOG_DBG() << "Private key found" << Log::Field("id", uuid::UUIDToString(privKey->mID));

        const auto* pubKey = FindObjectByID(pubKeys, privKey->mID);
        if (pubKey == pubKeys.end()) {
            privKey++;
            continue;
        }

        LOG_DBG() << "Public key found" << Log::Field("id", uuid::UUIDToString(pubKey->mID));

        auto cert = FindObjectByID(certs, privKey->mID);
        if (cert == certs.end()) {
            privKey++;
            continue;
        }

        LOG_DBG() << "Certificate found" << Log::Field("id", uuid::UUIDToString(cert->mID));

        // create certInfo
        auto x509Cert = MakeUnique<crypto::x509::Certificate>(mAllocator);
        if (!x509Cert) {
            return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
        }

        auto validCert = MakeUnique<CertInfo>(mAllocator);
        if (!validCert) {
            return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
        }

        auto err = GetX509Cert(session, cert->mHandle, *x509Cert);
        if (!err.IsNone()) {
            LOG_ERR() << "Can't get x509 certificate" << Log::Field("id", uuid::UUIDToString(cert->mID));
            return err;
        }

        err = CreateCertInfo(*x509Cert, privKey->mID, cert->mID, *validCert);
        if (!err.IsNone()) {
            return err;
        }

        // update containers
        err = infos.PushBack(*validCert);
        if (!err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }

        (void)certs.Erase(cert);
        (void)pubKeys.Erase(pubKey);
        privKey = privKeys.Erase(privKey);
    }

    return ErrorEnum::eNone;
}

Error PKCS11Module::GetValidRootInfo(
    const pkcs11::SessionContext& session, const Array<SearchObject>& certs, Array<CertInfo>& infos)
{
    for (const auto& cert : certs) {
        LOG_DBG() << "Certificate found" << Log::Field("id", uuid::UUIDToString(cert.mID));

        auto x509Cert = MakeUnique<crypto::x509::Certificate>(mAllocator);
        if (!x509Cert) {
            return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
        }

        auto validCert = MakeUnique<CertInfo>(mAllocator);
        if (!validCert) {
            return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
        }

        auto err = GetX509Cert(session, cert.mHandle, *x509Cert);
        if (!err.IsNone()) {
            LOG_ERR() << "Can't get x509 certificate" << Log::Field("id", uuid::UUIDToString(cert.mID));

            return err;
        }

        err = CreateCertInfo(*x509Cert, Array<uint8_t>(), cert.mID, *validCert);
        if (!err.IsNone()) {
            return err;
        }

        err = infos.PushBack(*validCert);
        if (!err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    }

    return ErrorEnum::eNone;
}

PKCS11Module::SearchObject* PKCS11Module::FindObjectByID(Array<SearchObject>& array, const Array<uint8_t>& id)
{
    for (auto* cur = array.begin(); cur != array.end(); cur++) {
        if (cur->mID == id) {
            return cur;
        }
    }

    return array.end();
}

Error PKCS11Module::GetX509Cert(
    const pkcs11::SessionContext& session, pkcs11::ObjectHandle object, crypto::x509::Certificate& cert)
{
    static constexpr auto cCertAttrCount = 3;

    auto certBuffer = MakeUnique<DERCert>(mAllocator);
    if (!certBuffer) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    CK_OBJECT_CLASS     objClass = 0;
    CK_CERTIFICATE_TYPE certType = 0;

    (void)certBuffer->Resize(certBuffer->MaxSize());

    StaticArray<pkcs11::AttributeType, cCertAttrCount> types;
    StaticArray<Array<uint8_t>, cCertAttrCount>        values;

    auto err = types.PushBack(CKA_CLASS);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    err = types.PushBack(CKA_CERTIFICATE_TYPE);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    err = types.PushBack(CKA_VALUE);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    err = values.PushBack(Array<uint8_t>(reinterpret_cast<uint8_t*>(&objClass), sizeof(objClass)));
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    err = values.PushBack(Array<uint8_t>(reinterpret_cast<uint8_t*>(&certType), sizeof(certType)));
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    err = values.PushBack(*certBuffer);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    err = session.GetAttributeValues(object, types, values);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (objClass != CKO_CERTIFICATE) {
        LOG_ERR() << "PKCS11 object class mismatch" << Log::Field("expected", CKO_CERTIFICATE)
                  << Log::Field("actual", objClass);

        return AOS_ERROR_WRAP(ErrorEnum::eFailed);
    }

    // FindObject does not filter CKA_CERTIFICATE_TYPE.
    if (certType != CKC_X_509) {
        LOG_ERR() << "PKCS11 certificate type mismatch" << Log::Field("expected", CKC_X_509)
                  << Log::Field("actual", certType);

        return AOS_ERROR_WRAP(ErrorEnum::eFailed);
    }

    if (values[2].IsEmpty()) {
        LOG_ERR() << "PKCS11 certificate CKA_VALUE is empty";

        return AOS_ERROR_WRAP(ErrorEnum::eFailed);
    }

    // CKA_ID / CKA_LABEL: no need to recheck after get, FindObject already read them from this handle.
    err = mCryptoProvider->DERToX509Cert(values[2], cert);
    if (!err.IsNone()) {
        LOG_ERR() << "PKCS11 certificate CKA_VALUE is not a valid X.509 DER certificate" << Log::Field(err);

        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error PKCS11Module::CreateCertInfo(const crypto::x509::Certificate& cert, const Array<uint8_t>& keyID,
    const Array<uint8_t>& certID, CertInfo& certInfo)
{
    certInfo.mIssuer   = cert.mIssuer;
    certInfo.mNotAfter = cert.mNotAfter;
    certInfo.mSerial   = cert.mSerial;

    auto err = CreateURL(mStorageID, certID, certInfo.mCertURL);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    // Root certs have no private key, so mKeyURL is left empty in that case.
    if (keyID.IsEmpty()) {
        return ErrorEnum::eNone;
    }

    err = CreateURL(mStorageID, keyID, certInfo.mKeyURL);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error PKCS11Module::CreateInvalidURLs(const Array<SearchObject>& objects, Array<StaticString<cURLLen>>& urls)
{
    StaticString<cURLLen> url;

    for (const auto& cert : objects) {
        auto err = CreateURL(mStorageID, cert.mID, url);
        if (!err.IsNone()) {
            return err;
        }

        err = urls.PushBack(url);
        if (err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    }

    return ErrorEnum::eNone;
}

void PKCS11Module::PrintInvalidObjects(const String& objectType, const Array<SearchObject>& objects) const
{
    for (const auto& object : objects) {
        LOG_WRN() << "Invalid " << objectType << " found: storageID=" << mStorageID
                  << ", id=" << uuid::UUIDToString(object.mID);
    }
}

} // namespace aos::iam::certhandler
