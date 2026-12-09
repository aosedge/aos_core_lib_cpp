/*
 * Copyright (C) 2024 Renesas Electronics Corporation.
 * Copyright (C) 2024 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef AOS_CORE_IAM_TESTS_MOCKS_CERTHANDLERMOCK_HPP_
#define AOS_CORE_IAM_TESTS_MOCKS_CERTHANDLERMOCK_HPP_

#include <gmock/gmock.h>

#include <core/iam/certhandler/certhandler.hpp>

namespace aos::iam::certhandler {
/**
 * Certificate handler mock.
 */
class CertHandlerMock : public CertHandlerItf {
public:
    MOCK_METHOD(Error, GetStorageIDs, (Array<StaticString<cStorageIDLen>>&), (const override));
    MOCK_METHOD(Error, SetOwner, (const String&, const String&), (override));
    MOCK_METHOD(Error, Clear, (const String&), (override));
    MOCK_METHOD(Error, CreateKey, (const String&, const String&, const String&, String&), (override));
    MOCK_METHOD(Error, ApplyCertificate, (const String&, const String&, CertInfo&), (override));
    MOCK_METHOD(
        Error, UpdateRootCerts, (const Array<StaticString<crypto::cCertPEMLen>>&, Array<CertInfo>&), (override));
    MOCK_METHOD(Error, CreateSelfSignedCert, (const String&, const String&), (override));
    MOCK_METHOD(RetWithError<ModuleConfig>, GetModuleConfig, (const String&), (const, override));
    MOCK_METHOD(
        Error, GetCertKey, (const String&, const Array<uint8_t>&, const Array<uint8_t>&, CertInfo&), (const override));
    MOCK_METHOD(Error, GetRootCerts, (Array<CertInfo>&), (const override));
    MOCK_METHOD(Error, SubscribeCertKeyListener, (const String&, iamclient::CertKeyListenerItf&), (override));
    MOCK_METHOD(Error, SubscribeRootCertsListener, (iamclient::CertKeyListenerItf&), (override));
    MOCK_METHOD(Error, UnsubscribeListener, (iamclient::CertKeyListenerItf&), (override));
};

/**
 * HSM data storage mock.
 */
class HSMDataStorageMock : public HSMDataStorageItf {
public:
    MOCK_METHOD(Error, GetHSMData, (const String&, const String&, String&), (override));
    MOCK_METHOD(Error, SetHSMData, (const String&, const String&, const String&), (override));
    MOCK_METHOD(Error, RemoveHSMData, (const String&, const String&), (override));
};

/**
 * Provides interface to mock HSM interface.
 */
class HSMMock : public HSMItf {
public:
    MOCK_METHOD(Error, SetOwner, (const String&), (override));
    MOCK_METHOD(Error, Clear, (), (override));
    MOCK_METHOD(
        RetWithError<SharedPtr<crypto::PrivateKeyItf>>, CreateKey, (const String&, const crypto::KeyType&), (override));
    MOCK_METHOD(Error, ApplyCert, (const Array<crypto::x509::Certificate>&, CertInfo&, String&), (override));
    MOCK_METHOD(Error, AddCert, (const crypto::x509::Certificate&, const String&, CertInfo&), (override));
    MOCK_METHOD(Error, RemoveCert, (const String&, const String&), (override));
    MOCK_METHOD(Error, RemoveKey, (const String&, const String&), (override));
    MOCK_METHOD(Error, ValidateKeysCertificates,
        (Array<StaticString<cURLLen>>&, Array<StaticString<cURLLen>>&, Array<CertInfo>&), (override));
    MOCK_METHOD(Error, ValidateRootCertificates, (Array<CertInfo>&), (override));
    MOCK_METHOD(Error, GetData, (const String&, String&), (override));
    MOCK_METHOD(Error, SetData, (const String&, const String&), (override));
    MOCK_METHOD(Error, RemoveData, (const String&), (override));
};

} // namespace aos::iam::certhandler

#endif
