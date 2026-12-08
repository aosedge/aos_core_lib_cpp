/*
 * Copyright (C) 2024 Renesas Electronics Corporation.
 * Copyright (C) 2024 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <core/common/crypto/cryptoutils.hpp>
#include <core/common/tools/logger.hpp>

#include "provisionmanager.hpp"

namespace aos::iam::provisionmanager {

/***********************************************************************************************************************
 * Public
 **********************************************************************************************************************/

Error ProvisionManager::Init(ProvisionManagerCallbackItf& callback, certhandler::CertHandlerItf& certHandler,
    crypto::CertLoaderItf& certLoader, AllocatorItf& allocator)
{
    LOG_DBG() << "Init provision manager";

    mCallback    = &callback;
    mCertHandler = &certHandler;
    mCertLoader  = &certLoader;
    mAllocator   = &allocator;

    return aos::ErrorEnum::eNone;
}

Error ProvisionManager::StartProvisioning(const String& password)
{
    LOG_INF() << "Start provisioning";

    auto err = mCallback->OnStartProvisioning(password);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    StorageIDs storageIDs;

    err = mCertHandler->GetStorageIDs(storageIDs);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    for (const auto& storageID : storageIDs) {
        LOG_DBG() << "Clear cert storage" << Log::Field("type", storageID);

        err = mCertHandler->Clear(storageID);
        if (!err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    }

    for (const auto& storageID : storageIDs) {
        LOG_DBG() << "Set owner" << Log::Field("type", storageID);

        err = mCertHandler->SetOwner(storageID, password);
        if (!err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }

        auto certModuleConfig = mCertHandler->GetModuleConfig(storageID);
        if (!certModuleConfig.mError.IsNone()) {
            return AOS_ERROR_WRAP(certModuleConfig.mError);
        }

        if (certModuleConfig.mValue.mCertType == certhandler::CertModuleTypeEnum::eSelfSigned) {
            LOG_DBG() << "Create self signed cert" << Log::Field("type", storageID);

            err = mCertHandler->CreateSelfSignedCert(storageID, password);
            if (!err.IsNone()) {
                return AOS_ERROR_WRAP(err);
            }
        }
    }

    err = mCallback->OnEncryptDisk(password);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return aos::ErrorEnum::eNone;
}

Error ProvisionManager::FinishProvisioning(const String& password, String& systemID)
{
    LOG_INF() << "Finish provisioning";

    systemID.Clear();

    StaticString<cIDLen> certsSystemID;

    if (auto err = GetCertsSystemID(certsSystemID); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto err = mCallback->OnFinishProvisioning(password); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto err = systemID.Assign(certsSystemID); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    LOG_INF() << "Provisioning finished" << Log::Field("systemID", systemID);

    return ErrorEnum::eNone;
}

Error ProvisionManager::Deprovision(const String& password)
{
    LOG_INF() << "Deprovision";

    return AOS_ERROR_WRAP(mCallback->OnDeprovision(password));
}

RetWithError<StorageIDs> ProvisionManager::GetCertKeyStorageIDs() const
{
    LOG_DBG() << "Get cert types";

    StorageIDs storageIDs;

    if (auto err = mCertHandler->GetStorageIDs(storageIDs); !err.IsNone()) {
        return {storageIDs, AOS_ERROR_WRAP(err)};
    }

    for (auto it = storageIDs.begin(); it != storageIDs.end();) {
        auto certModuleConfig = mCertHandler->GetModuleConfig(*it);
        if (!certModuleConfig.mError.IsNone()) {
            return {storageIDs, AOS_ERROR_WRAP(certModuleConfig.mError)};
        }

        if (certModuleConfig.mValue.mCertType == certhandler::CertModuleTypeEnum::eCertKeyPair) {
            ++it;

            continue;
        }

        it = storageIDs.Erase(it);
    }

    return {storageIDs, aos::ErrorEnum::eNone};
}

Error ProvisionManager::CreateKey(const String& storageID, const String& subject, const String& password, String& csr)
{
    LOG_DBG() << "Create key" << Log::Field("type", storageID) << Log::Field("subject", subject);

    return AOS_ERROR_WRAP(mCertHandler->CreateKey(storageID, subject, password, csr));
}

Error ProvisionManager::ApplyCert(const String& storageID, const String& pemCert, CertInfo& certInfo)
{
    LOG_DBG() << "Apply cert" << Log::Field("type", storageID);

    return AOS_ERROR_WRAP(mCertHandler->ApplyCertificate(storageID, pemCert, certInfo));
}

Error ProvisionManager::UpdateRootCerts(
    const Array<StaticString<crypto::cCertPEMLen>>& pemCerts, Array<CertInfo>& infos)
{
    LOG_DBG() << "Update root certs" << Log::Field("count", pemCerts.Size());

    // CryptoHelper loads the trust set only during Init; consumers must restart to pick up the new roots.
    return AOS_ERROR_WRAP(mCertHandler->UpdateRootCerts(pemCerts, infos));
}

/***********************************************************************************************************************
 * Private
 **********************************************************************************************************************/

Error ProvisionManager::GetCertsSystemID(String& systemID) const
{
    auto [storageIDs, err] = GetCertKeyStorageIDs();
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    auto certInfo = MakeUnique<CertInfo>(mAllocator);
    if (!certInfo) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    bool isFirstCert = true;

    systemID.Clear();

    for (const auto& storageID : storageIDs) {
        err = mCertHandler->GetCertKey(storageID, {}, {}, *certInfo);
        if (err.Is(ErrorEnum::eNotFound)) {
            LOG_DBG() << "No certificate in storage" << Log::Field("storageID", storageID);

            continue;
        }

        if (!err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }

        // A certificate without the system ID has the empty one: all the certificates shall have the same value.
        StaticString<cIDLen> certSystemID;

        err = crypto::GetSystemIDFromCertURL(*mCertLoader, certInfo->mCertURL, certSystemID);
        if (!err.IsNone() && !err.Is(ErrorEnum::eNotFound)) {
            return AOS_ERROR_WRAP(err);
        }

        if (isFirstCert) {
            if (err = systemID.Assign(certSystemID); !err.IsNone()) {
                return AOS_ERROR_WRAP(err);
            }

            isFirstCert = false;

            continue;
        }

        if (systemID != certSystemID) {
            systemID.Clear();

            return AOS_ERROR_WRAP(Error(ErrorEnum::eInvalidArgument, "system ID differs between certificates"));
        }
    }

    return ErrorEnum::eNone;
}

} // namespace aos::iam::provisionmanager
