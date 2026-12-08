/*
 * Copyright (C) 2024 Renesas Electronics Corporation.
 * Copyright (C) 2024 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef AOS_CORE_IAM_TESTS_MOCKS_PROVISIONMANAGERMOCK_HPP_
#define AOS_CORE_IAM_TESTS_MOCKS_PROVISIONMANAGERMOCK_HPP_

#include <gmock/gmock.h>

#include <core/iam/provisionmanager/itf/provisionmanager.hpp>

namespace aos::iam::provisionmanager {

/**
 * Provision manager callback mock.
 */
class ProvisionManagerCallbackMock : public ProvisionManagerCallbackItf {
public:
    MOCK_METHOD(Error, OnStartProvisioning, (const String&), (override));
    MOCK_METHOD(Error, OnFinishProvisioning, (const String&), (override));
    MOCK_METHOD(Error, OnDeprovision, (const String&), (override));
    MOCK_METHOD(Error, OnEncryptDisk, (const String&), (override));
};

/**
 * ProvisionManager interface mock
 */
class ProvisionManagerMock : public ProvisionManagerItf {
public:
    MOCK_METHOD(Error, StartProvisioning, (const String& password), (override));
    MOCK_METHOD(RetWithError<StorageIDs>, GetCertKeyStorageIDs, (), (const override));
    MOCK_METHOD(Error, CreateKey, (const String& storageID, const String& subject, const String& password, String& csr),
        (override));
    MOCK_METHOD(Error, ApplyCert, (const String& storageID, const String& pemCert, CertInfo& certInfo), (override));
    MOCK_METHOD(
        Error, UpdateRootCerts, (const Array<StaticString<crypto::cCertPEMLen>>&, Array<CertInfo>&), (override));
    MOCK_METHOD(Error, FinishProvisioning, (const String& password), (override));
    MOCK_METHOD(Error, GetSystemID, (String&), (const, override));
    MOCK_METHOD(Error, Deprovision, (const String& password), (override));
};

} // namespace aos::iam::provisionmanager

#endif
