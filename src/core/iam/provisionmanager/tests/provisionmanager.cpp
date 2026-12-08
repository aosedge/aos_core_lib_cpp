/*
 * Copyright (C) 2024 Renesas Electronics Corporation.
 * Copyright (C) 2024 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string>
#include <vector>

#include <gmock/gmock.h>

#include <core/common/tests/utils/utils.hpp>
#include <core/common/tools/heapallocator.hpp>
#include <core/iam/provisionmanager/provisionmanager.hpp>
#include <core/iam/tests/mocks/certhandlermock.hpp>
#include <core/iam/tests/mocks/certloadermock.hpp>
#include <core/iam/tests/mocks/provisionmanagermock.hpp>

using namespace testing;
using namespace aos::iam;
using namespace aos::iam::provisionmanager;
using namespace aos::tests::utils;

/***********************************************************************************************************************
 * Suite
 **********************************************************************************************************************/

class ProvisionManagerTest : public testing::Test {
protected:
    struct StorageCert {
        std::string                     mStorageID;
        certhandler::CertModuleTypeEnum mType;
        aos::Error                      mGetCertErr;
        std::vector<std::string>        mSubjectURLs;
        aos::Error                      mLoadErr;
    };

    void SetUp() override { mProvisionManager.Init(mCallback, mCertHandler, mCertLoader, mAllocator); }

    // Matches aos::String against std::string by value (aos::String is a non-owning view).
    static Matcher<const aos::String&> StrEq(const std::string& expected)
    {
        return Truly([expected](const aos::String& str) { return expected == str.CStr(); });
    }

    // Expects the storage IDs, module configs, current certs and cert chains of the given storages.
    void ExpectStorages(const std::vector<StorageCert>& storages)
    {
        StorageIDs storageIDs;

        for (const auto& storage : storages) {
            ASSERT_TRUE(storageIDs.EmplaceBack(storage.mStorageID.c_str()).IsNone());
        }

        EXPECT_CALL(mCertHandler, GetStorageIDs)
            .WillRepeatedly(DoAll(SetArgReferee<0>(storageIDs), Return(aos::ErrorEnum::eNone)));

        for (const auto& storage : storages) {
            certhandler::ModuleConfig moduleConfig;

            moduleConfig.mCertType = storage.mType;

            EXPECT_CALL(mCertHandler, GetModuleConfig(StrEq(storage.mStorageID)))
                .WillRepeatedly(Return(aos::RetWithError<certhandler::ModuleConfig>(moduleConfig)));

            if (storage.mType != certhandler::CertModuleTypeEnum::eCertKeyPair) {
                EXPECT_CALL(mCertHandler, GetCertKey(StrEq(storage.mStorageID), _, _, _)).Times(0);

                continue;
            }

            const auto certURL = "file:///" + storage.mStorageID + ".pem";

            EXPECT_CALL(mCertHandler, GetCertKey(StrEq(storage.mStorageID), _, _, _))
                .WillOnce(Invoke([storage, certURL](const aos::String&, const aos::Array<uint8_t>& issuer,
                                     const aos::Array<uint8_t>& serial, aos::CertInfo& certInfo) {
                    EXPECT_TRUE(issuer.IsEmpty());
                    EXPECT_TRUE(serial.IsEmpty());

                    if (!storage.mGetCertErr.IsNone()) {
                        return storage.mGetCertErr;
                    }

                    certInfo.mCertURL = certURL.c_str();

                    return aos::Error(aos::ErrorEnum::eNone);
                }));

            if (!storage.mGetCertErr.IsNone()) {
                continue;
            }

            EXPECT_CALL(mCertLoader, LoadCertsChainByURL(StrEq(certURL)))
                .WillOnce(Invoke([this, storage](const aos::String&) {
                    if (!storage.mLoadErr.IsNone()) {
                        return aos::RetWithError<aos::SharedPtr<aos::crypto::x509::CertificateChain>>(
                            nullptr, storage.mLoadErr);
                    }

                    auto chain = aos::MakeShared<aos::crypto::x509::CertificateChain>(&mAllocator);

                    chain->EmplaceBack();

                    for (const auto& url : storage.mSubjectURLs) {
                        chain->Back().mSubjectURLs.EmplaceBack(url.c_str());
                    }

                    return aos::RetWithError<aos::SharedPtr<aos::crypto::x509::CertificateChain>>(chain);
                }));
        }
    }

    // mAllocator must be declared before the objects that allocate from it.
    aos::HeapAllocator           mAllocator;
    ProvisionManagerCallbackMock mCallback;
    certhandler::CertHandlerMock mCertHandler;
    aos::crypto::CertLoaderMock  mCertLoader;
    ProvisionManager             mProvisionManager;
};

namespace {

constexpr auto cKeyPair    = certhandler::CertModuleTypeEnum::eCertKeyPair;
constexpr auto cSelfSigned = certhandler::CertModuleTypeEnum::eSelfSigned;
constexpr auto cRootCerts  = certhandler::CertModuleTypeEnum::eRootCerts;

const std::string cUnit1URN = "urn:aos:unit:unit-1";
const std::string cUnit2URN = "urn:aos:unit:unit-2";

} // namespace

/***********************************************************************************************************************
 * Tests
 * **********************************************************************************************************************/

TEST_F(ProvisionManagerTest, StartProvisioningSucceeds)
{
    StorageIDs generatedStorageIDs;

    generatedStorageIDs.EmplaceBack("storageID1");
    generatedStorageIDs.EmplaceBack("storageID2");
    generatedStorageIDs.EmplaceBack("storageID3");
    generatedStorageIDs.EmplaceBack("diskEncryption");

    EXPECT_CALL(mCallback, OnStartProvisioning).Times(1);
    EXPECT_CALL(mCertHandler, GetStorageIDs)
        .Times(1)
        .WillOnce(DoAll(SetArgReferee<0>(generatedStorageIDs), Return(aos::ErrorEnum::eNone)));

    certhandler::ModuleConfig moduleConfig1;
    certhandler::ModuleConfig moduleConfig2;
    certhandler::ModuleConfig moduleConfig3;
    certhandler::ModuleConfig moduleConfig4;

    moduleConfig1.mCertType = aos::iam::certhandler::CertModuleTypeEnum::eCertKeyPair;
    moduleConfig2.mCertType = aos::iam::certhandler::CertModuleTypeEnum::eCertKeyPair;
    moduleConfig3.mCertType = aos::iam::certhandler::CertModuleTypeEnum::eSelfSigned;
    moduleConfig4.mCertType = aos::iam::certhandler::CertModuleTypeEnum::eSelfSigned;

    EXPECT_CALL(mCertHandler, Clear).Times(4);
    EXPECT_CALL(mCertHandler, SetOwner).Times(4);
    EXPECT_CALL(mCertHandler, GetModuleConfig)
        .Times(4)
        .WillOnce(Return(aos::RetWithError<certhandler::ModuleConfig>(moduleConfig1)))
        .WillOnce(Return(aos::RetWithError<certhandler::ModuleConfig>(moduleConfig2)))
        .WillOnce(Return(aos::RetWithError<certhandler::ModuleConfig>(moduleConfig3)))
        .WillOnce(Return(aos::RetWithError<certhandler::ModuleConfig>(moduleConfig4)));

    EXPECT_CALL(mCertHandler, CreateSelfSignedCert).Times(2);
    EXPECT_CALL(mCallback, OnEncryptDisk).Times(1);

    const auto err = mProvisionManager.StartProvisioning("password");
    EXPECT_TRUE(err.IsNone()) << err.Message();
}

TEST_F(ProvisionManagerTest, StartProvisioningFails)
{
    StorageIDs generatedStorageIDs;

    generatedStorageIDs.EmplaceBack("storageID1");
    generatedStorageIDs.EmplaceBack("storageID2");
    generatedStorageIDs.EmplaceBack("storageID3");
    generatedStorageIDs.EmplaceBack("diskEncryption");

    EXPECT_CALL(mCallback, OnStartProvisioning).Times(1);
    EXPECT_CALL(mCertHandler, GetStorageIDs)
        .Times(1)
        .WillOnce(DoAll(SetArgReferee<0>(generatedStorageIDs), Return(aos::ErrorEnum::eNone)));

    EXPECT_CALL(mCertHandler, Clear).WillOnce(Return(aos::ErrorEnum::eFailed));
    EXPECT_CALL(mCertHandler, SetOwner).Times(0);

    auto err = mProvisionManager.StartProvisioning("password");
    EXPECT_TRUE(!err.IsNone()) << err.Message();

    EXPECT_CALL(mCallback, OnStartProvisioning).Times(1);
    EXPECT_CALL(mCertHandler, GetStorageIDs)
        .Times(1)
        .WillOnce(DoAll(SetArgReferee<0>(generatedStorageIDs), Return(aos::ErrorEnum::eNone)));
    EXPECT_CALL(mCertHandler, Clear).Times(4);
    EXPECT_CALL(mCertHandler, SetOwner).WillOnce(Return(aos::ErrorEnum::eFailed));
    EXPECT_CALL(mCertHandler, GetModuleConfig).Times(0);

    err = mProvisionManager.StartProvisioning("password");
    EXPECT_TRUE(!err.IsNone()) << err.Message();
}

TEST_F(ProvisionManagerTest, StartProvisioningDiscEncryptionFails)
{
    StorageIDs generatedStorageIDs;

    generatedStorageIDs.EmplaceBack("storageID1");
    generatedStorageIDs.EmplaceBack("storageID2");
    generatedStorageIDs.EmplaceBack("storageID3");
    generatedStorageIDs.EmplaceBack("diskEncryption");

    EXPECT_CALL(mCallback, OnStartProvisioning).Times(1);
    EXPECT_CALL(mCertHandler, GetStorageIDs)
        .Times(1)
        .WillOnce(DoAll(SetArgReferee<0>(generatedStorageIDs), Return(aos::ErrorEnum::eNone)));

    EXPECT_CALL(mCertHandler, Clear).Times(4);
    EXPECT_CALL(mCertHandler, SetOwner).Times(4);

    certhandler::ModuleConfig moduleConfig1;
    certhandler::ModuleConfig moduleConfig2;
    certhandler::ModuleConfig moduleConfig3;
    certhandler::ModuleConfig moduleConfig4;

    moduleConfig1.mCertType = aos::iam::certhandler::CertModuleTypeEnum::eCertKeyPair;
    moduleConfig2.mCertType = aos::iam::certhandler::CertModuleTypeEnum::eCertKeyPair;
    moduleConfig3.mCertType = aos::iam::certhandler::CertModuleTypeEnum::eSelfSigned;
    moduleConfig4.mCertType = aos::iam::certhandler::CertModuleTypeEnum::eSelfSigned;

    EXPECT_CALL(mCertHandler, GetModuleConfig)
        .Times(4)
        .WillOnce(Return(aos::RetWithError<certhandler::ModuleConfig>(moduleConfig1)))
        .WillOnce(Return(aos::RetWithError<certhandler::ModuleConfig>(moduleConfig2)))
        .WillOnce(Return(aos::RetWithError<certhandler::ModuleConfig>(moduleConfig3)))
        .WillOnce(Return(aos::RetWithError<certhandler::ModuleConfig>(moduleConfig4)));
    EXPECT_CALL(mCertHandler, CreateSelfSignedCert)
        .WillOnce(Return(aos::ErrorEnum::eNone))
        .WillOnce(Return(aos::ErrorEnum::eFailed));

    auto err = mProvisionManager.StartProvisioning("password");

    EXPECT_TRUE(!err.IsNone()) << err.Message();

    EXPECT_CALL(mCallback, OnStartProvisioning).Times(1);
    EXPECT_CALL(mCertHandler, GetStorageIDs)
        .Times(1)
        .WillOnce(DoAll(SetArgReferee<0>(generatedStorageIDs), Return(aos::ErrorEnum::eNone)));
    EXPECT_CALL(mCertHandler, Clear).Times(4);
    EXPECT_CALL(mCertHandler, SetOwner).Times(4);
    EXPECT_CALL(mCertHandler, GetModuleConfig)
        .Times(4)
        .WillOnce(Return(aos::RetWithError<certhandler::ModuleConfig>(moduleConfig1)))
        .WillOnce(Return(aos::RetWithError<certhandler::ModuleConfig>(moduleConfig2)))
        .WillOnce(Return(aos::RetWithError<certhandler::ModuleConfig>(moduleConfig3)))
        .WillOnce(Return(aos::RetWithError<certhandler::ModuleConfig>(moduleConfig4)));
    EXPECT_CALL(mCertHandler, CreateSelfSignedCert).Times(2);
    EXPECT_CALL(mCallback, OnEncryptDisk).WillOnce(Return(aos::ErrorEnum::eFailed));

    err = mProvisionManager.StartProvisioning("password");
    EXPECT_TRUE(!err.IsNone()) << err.Message();
}

TEST_F(ProvisionManagerTest, GetCertKeyStorageIDs)
{
    StorageIDs                generatedStorageIDs;
    StorageIDs                expectedStorageIDs;
    certhandler::ModuleConfig moduleConfig1;
    certhandler::ModuleConfig moduleConfig2;
    certhandler::ModuleConfig moduleConfig3;
    certhandler::ModuleConfig moduleConfig4;

    generatedStorageIDs.EmplaceBack("storageID1");
    generatedStorageIDs.EmplaceBack("storageID2");
    generatedStorageIDs.EmplaceBack("storageID3");
    generatedStorageIDs.EmplaceBack("diskEncryption");
    ASSERT_TRUE(expectedStorageIDs.EmplaceBack("storageID1").IsNone());
    ASSERT_TRUE(expectedStorageIDs.EmplaceBack("storageID2").IsNone());

    moduleConfig1.mCertType = aos::iam::certhandler::CertModuleTypeEnum::eCertKeyPair;
    moduleConfig2.mCertType = aos::iam::certhandler::CertModuleTypeEnum::eCertKeyPair;
    moduleConfig3.mCertType = aos::iam::certhandler::CertModuleTypeEnum::eSelfSigned;
    moduleConfig4.mCertType = aos::iam::certhandler::CertModuleTypeEnum::eSelfSigned;

    EXPECT_CALL(mCertHandler, GetStorageIDs)
        .Times(1)
        .WillOnce(DoAll(SetArgReferee<0>(generatedStorageIDs), Return(aos::ErrorEnum::eNone)));
    EXPECT_CALL(mCertHandler, GetModuleConfig)
        .Times(4)
        .WillOnce(Return(aos::RetWithError<certhandler::ModuleConfig>(moduleConfig1)))
        .WillOnce(Return(aos::RetWithError<certhandler::ModuleConfig>(moduleConfig2)))
        .WillOnce(Return(aos::RetWithError<certhandler::ModuleConfig>(moduleConfig3)))
        .WillOnce(Return(aos::RetWithError<certhandler::ModuleConfig>(moduleConfig4)));

    auto storageIDs = mProvisionManager.GetCertKeyStorageIDs();
    EXPECT_EQ(storageIDs, aos::RetWithError<StorageIDs>(expectedStorageIDs));
}

TEST_F(ProvisionManagerTest, FinishProvisioningNoSystemID)
{
    ExpectStorages({{"iam", cKeyPair, aos::ErrorEnum::eNone, {"urn:aos:domain:aosedge.io"}, aos::ErrorEnum::eNone},
        {"sm", cKeyPair, aos::ErrorEnum::eNone, {}, aos::ErrorEnum::eNone}});

    EXPECT_CALL(mCallback, OnFinishProvisioning(aos::String("password"))).WillOnce(Return(aos::ErrorEnum::eNone));

    auto err = mProvisionManager.FinishProvisioning("password");
    EXPECT_TRUE(err.IsNone()) << err.Message();
}

TEST_F(ProvisionManagerTest, FinishProvisioningSameSystemID)
{
    ExpectStorages({{"iam", cKeyPair, aos::ErrorEnum::eNone, {cUnit1URN}, aos::ErrorEnum::eNone},
        {"sm", cKeyPair, aos::ErrorEnum::eNone, {"urn:aos:domain:aosedge.io", cUnit1URN}, aos::ErrorEnum::eNone}});

    EXPECT_CALL(mCallback, OnFinishProvisioning).WillOnce(Return(aos::ErrorEnum::eNone));

    auto err = mProvisionManager.FinishProvisioning("password");
    EXPECT_TRUE(err.IsNone()) << err.Message();
}

TEST_F(ProvisionManagerTest, FinishProvisioningSystemIDInSomeCerts)
{
    const std::vector<std::vector<std::string>> subjectURLs[] = {{{cUnit1URN}, {}}, {{}, {cUnit1URN}}};

    for (const auto& urls : subjectURLs) {
        ExpectStorages({{"iam", cKeyPair, aos::ErrorEnum::eNone, urls[0], aos::ErrorEnum::eNone},
            {"sm", cKeyPair, aos::ErrorEnum::eNone, urls[1], aos::ErrorEnum::eNone}});

        EXPECT_CALL(mCallback, OnFinishProvisioning).Times(0);

        auto err = mProvisionManager.FinishProvisioning("password");
        EXPECT_TRUE(err.Is(aos::ErrorEnum::eInvalidArgument)) << err.Message();

        Mock::VerifyAndClearExpectations(&mCertHandler);
        Mock::VerifyAndClearExpectations(&mCertLoader);
        Mock::VerifyAndClearExpectations(&mCallback);
    }
}

TEST_F(ProvisionManagerTest, FinishProvisioningDifferentSystemIDs)
{
    ExpectStorages({{"iam", cKeyPair, aos::ErrorEnum::eNone, {cUnit1URN}, aos::ErrorEnum::eNone},
        {"sm", cKeyPair, aos::ErrorEnum::eNone, {cUnit2URN}, aos::ErrorEnum::eNone}});

    EXPECT_CALL(mCallback, OnFinishProvisioning).Times(0);

    auto err = mProvisionManager.FinishProvisioning("password");
    EXPECT_TRUE(err.Is(aos::ErrorEnum::eInvalidArgument)) << err.Message();
}

TEST_F(ProvisionManagerTest, FinishProvisioningGetCertFails)
{
    ExpectStorages({{"iam", cKeyPair, aos::ErrorEnum::eFailed, {}, aos::ErrorEnum::eNone}});

    EXPECT_CALL(mCallback, OnFinishProvisioning).Times(0);

    EXPECT_TRUE(mProvisionManager.FinishProvisioning("password").Is(aos::ErrorEnum::eFailed));
}

TEST_F(ProvisionManagerTest, FinishProvisioningCallbackFails)
{
    ExpectStorages({{"iam", cKeyPair, aos::ErrorEnum::eNone, {cUnit1URN}, aos::ErrorEnum::eNone}});

    EXPECT_CALL(mCallback, OnFinishProvisioning).WillOnce(Return(aos::ErrorEnum::eFailed));

    EXPECT_TRUE(mProvisionManager.FinishProvisioning("password").Is(aos::ErrorEnum::eFailed));
}

TEST_F(ProvisionManagerTest, GetSystemIDNoSystemID)
{
    ExpectStorages({{"iam", cKeyPair, aos::ErrorEnum::eNone, {"urn:aos:domain:aosedge.io"}, aos::ErrorEnum::eNone},
        {"sm", cKeyPair, aos::ErrorEnum::eNone, {}, aos::ErrorEnum::eNone}});

    aos::StaticString<aos::cIDLen> systemID {"stale"};

    auto err = mProvisionManager.GetSystemID(systemID);
    EXPECT_TRUE(err.IsNone()) << err.Message();
    EXPECT_TRUE(systemID.IsEmpty());
}

TEST_F(ProvisionManagerTest, GetSystemIDSameSystemID)
{
    ExpectStorages({{"iam", cKeyPair, aos::ErrorEnum::eNone, {cUnit1URN}, aos::ErrorEnum::eNone},
        {"sm", cKeyPair, aos::ErrorEnum::eNone, {"urn:aos:domain:aosedge.io", cUnit1URN}, aos::ErrorEnum::eNone}});

    aos::StaticString<aos::cIDLen> systemID;

    auto err = mProvisionManager.GetSystemID(systemID);
    EXPECT_TRUE(err.IsNone()) << err.Message();
    EXPECT_EQ(systemID, "unit-1");
}

TEST_F(ProvisionManagerTest, GetSystemIDInSomeCerts)
{
    const std::vector<std::vector<std::string>> subjectURLs[] = {{{cUnit1URN}, {}}, {{}, {cUnit1URN}}};

    for (const auto& urls : subjectURLs) {
        ExpectStorages({{"iam", cKeyPair, aos::ErrorEnum::eNone, urls[0], aos::ErrorEnum::eNone},
            {"sm", cKeyPair, aos::ErrorEnum::eNone, urls[1], aos::ErrorEnum::eNone}});

        aos::StaticString<aos::cIDLen> systemID {"stale"};

        auto err = mProvisionManager.GetSystemID(systemID);
        EXPECT_TRUE(err.Is(aos::ErrorEnum::eInvalidArgument)) << err.Message();
        EXPECT_TRUE(systemID.IsEmpty());

        Mock::VerifyAndClearExpectations(&mCertHandler);
        Mock::VerifyAndClearExpectations(&mCertLoader);
    }
}

TEST_F(ProvisionManagerTest, GetSystemIDDifferentSystemIDs)
{
    ExpectStorages({{"iam", cKeyPair, aos::ErrorEnum::eNone, {cUnit1URN}, aos::ErrorEnum::eNone},
        {"sm", cKeyPair, aos::ErrorEnum::eNone, {cUnit2URN}, aos::ErrorEnum::eNone}});

    aos::StaticString<aos::cIDLen> systemID {"stale"};

    auto err = mProvisionManager.GetSystemID(systemID);
    EXPECT_TRUE(err.Is(aos::ErrorEnum::eInvalidArgument)) << err.Message();
    EXPECT_TRUE(systemID.IsEmpty());
}

TEST_F(ProvisionManagerTest, GetSystemIDIgnoresNonKeyPairStorages)
{
    ExpectStorages({{"iam", cKeyPair, aos::ErrorEnum::eNone, {cUnit1URN}, aos::ErrorEnum::eNone},
        {"selfsigned", cSelfSigned, aos::ErrorEnum::eNone, {}, aos::ErrorEnum::eNone},
        {"root", cRootCerts, aos::ErrorEnum::eNone, {}, aos::ErrorEnum::eNone}});

    aos::StaticString<aos::cIDLen> systemID;

    auto err = mProvisionManager.GetSystemID(systemID);
    EXPECT_TRUE(err.IsNone()) << err.Message();
    EXPECT_EQ(systemID, "unit-1");
}

TEST_F(ProvisionManagerTest, GetSystemIDSkipsStorageWithoutCert)
{
    ExpectStorages({{"iam", cKeyPair, aos::ErrorEnum::eNone, {cUnit1URN}, aos::ErrorEnum::eNone},
        {"sm", cKeyPair, aos::ErrorEnum::eNotFound, {}, aos::ErrorEnum::eNone}});

    aos::StaticString<aos::cIDLen> systemID;

    auto err = mProvisionManager.GetSystemID(systemID);
    EXPECT_TRUE(err.IsNone()) << err.Message();
    EXPECT_EQ(systemID, "unit-1");
}

TEST_F(ProvisionManagerTest, GetSystemIDNoCerts)
{
    ExpectStorages({{"iam", cKeyPair, aos::ErrorEnum::eNotFound, {}, aos::ErrorEnum::eNone}});

    aos::StaticString<aos::cIDLen> systemID {"stale"};

    auto err = mProvisionManager.GetSystemID(systemID);
    EXPECT_TRUE(err.IsNone()) << err.Message();
    EXPECT_TRUE(systemID.IsEmpty());
}

TEST_F(ProvisionManagerTest, GetSystemIDGetCertFails)
{
    ExpectStorages({{"iam", cKeyPair, aos::ErrorEnum::eFailed, {}, aos::ErrorEnum::eNone}});

    aos::StaticString<aos::cIDLen> systemID;

    EXPECT_TRUE(mProvisionManager.GetSystemID(systemID).Is(aos::ErrorEnum::eFailed));
}

TEST_F(ProvisionManagerTest, GetSystemIDLoadCertFails)
{
    ExpectStorages({{"iam", cKeyPair, aos::ErrorEnum::eNone, {}, aos::ErrorEnum::eFailed}});

    aos::StaticString<aos::cIDLen> systemID;

    EXPECT_TRUE(mProvisionManager.GetSystemID(systemID).Is(aos::ErrorEnum::eFailed));
}

TEST_F(ProvisionManagerTest, GetSystemIDGetStorageIDsFails)
{
    EXPECT_CALL(mCertHandler, GetStorageIDs).WillOnce(Return(aos::ErrorEnum::eFailed));

    aos::StaticString<aos::cIDLen> systemID;

    EXPECT_TRUE(mProvisionManager.GetSystemID(systemID).Is(aos::ErrorEnum::eFailed));
}

TEST_F(ProvisionManagerTest, CreateKey)
{
    aos::String generatedCsr {"csr"};

    EXPECT_CALL(mCertHandler, CreateKey)
        .Times(1)
        .WillOnce(DoAll(SetArgReferee<3>(generatedCsr), Return(aos::ErrorEnum::eNone)));

    aos::StaticString<aos::crypto::cCSRPEMLen> csr;

    auto err = mProvisionManager.CreateKey("storageID", "subject", "password", csr);
    EXPECT_TRUE(err.IsNone()) << err.Message();
    EXPECT_EQ(csr, generatedCsr);
}

TEST_F(ProvisionManagerTest, CreateKeyFails)
{
    EXPECT_CALL(mCertHandler, CreateKey).WillOnce(Return(aos::ErrorEnum::eFailed));

    aos::StaticString<aos::crypto::cCSRPEMLen> csr;

    auto err = mProvisionManager.CreateKey("storageID", "subject", "password", csr);
    EXPECT_TRUE(!err.IsNone()) << err.Message();
}

TEST_F(ProvisionManagerTest, ApplyCert)
{
    auto convertByteArrayToAosArray = [](const char* data, size_t size) -> aos::Array<uint8_t> {
        return {reinterpret_cast<const uint8_t*>(data), size};
    };

    int64_t now_sec  = static_cast<int64_t>(time(nullptr));
    int64_t now_nsec = 0;

    aos::CertInfo generatedCertInfo;

    generatedCertInfo.mIssuer  = convertByteArrayToAosArray("issuer", strlen("issuer")),
    generatedCertInfo.mSerial  = convertByteArrayToAosArray("serial", strlen("serial")),
    generatedCertInfo.mCertURL = "certURL", generatedCertInfo.mKeyURL = "keyURL",
    generatedCertInfo.mNotAfter = aos::Time::Unix(now_sec, now_nsec).Add(aos::Time::cYear),

    EXPECT_CALL(mCertHandler, ApplyCertificate)
        .Times(1)
        .WillOnce(DoAll(SetArgReferee<2>(generatedCertInfo), Return(aos::ErrorEnum::eNone)));

    aos::CertInfo certInfo;

    auto err = mProvisionManager.ApplyCert("storageID", "pemCert", certInfo);
    EXPECT_TRUE(err.IsNone()) << err.Message();
    EXPECT_EQ(certInfo, generatedCertInfo);
}

TEST_F(ProvisionManagerTest, Deprovision)
{
    EXPECT_CALL(mCallback, OnDeprovision).WillOnce(Return(aos::ErrorEnum::eNone));

    auto err = mProvisionManager.Deprovision("password");
    EXPECT_TRUE(err.IsNone()) << err.Message();

    EXPECT_CALL(mCallback, OnDeprovision).WillOnce(Return(aos::ErrorEnum::eFailed));

    err = mProvisionManager.Deprovision("password");
    EXPECT_TRUE(!err.IsNone()) << err.Message();
}

TEST_F(ProvisionManagerTest, UpdateRootCertsSucceeds)
{
    aos::StaticArray<aos::StaticString<aos::crypto::cCertPEMLen>, 1> pemCerts;
    aos::CertInfo                                                    certInfo;
    aos::StaticArray<aos::CertInfo, 1>                               generatedCerts;
    aos::StaticArray<aos::CertInfo, 1>                               infos;

    ASSERT_TRUE(pemCerts.EmplaceBack("pem-root-cert").IsNone());
    certInfo.mCertURL = "root-cert-url";
    ASSERT_TRUE(generatedCerts.PushBack(certInfo).IsNone());

    EXPECT_CALL(mCertHandler, UpdateRootCerts(_, _))
        .WillOnce(DoAll(SetArgReferee<1>(generatedCerts), Return(aos::ErrorEnum::eNone)));

    EXPECT_TRUE(mProvisionManager.UpdateRootCerts(pemCerts, infos).IsNone());
    EXPECT_EQ(infos, ConvertToArray({certInfo}));
}

TEST_F(ProvisionManagerTest, UpdateRootCertsFails)
{
    aos::StaticArray<aos::StaticString<aos::crypto::cCertPEMLen>, 1> pemCerts;
    aos::StaticArray<aos::CertInfo, 1>                               infos;

    ASSERT_TRUE(pemCerts.EmplaceBack("pem-root-cert").IsNone());

    EXPECT_CALL(mCertHandler, UpdateRootCerts(_, _)).WillOnce(Return(aos::ErrorEnum::eFailed));

    EXPECT_TRUE(mProvisionManager.UpdateRootCerts(pemCerts, infos).Is(aos::ErrorEnum::eFailed));
}

TEST_F(ProvisionManagerTest, StartProvisioningCallbackAndCertHandlerErrors)
{
    StorageIDs storageIDs;

    storageIDs.EmplaceBack("storageID1");

    EXPECT_CALL(mCallback, OnStartProvisioning).WillOnce(Return(aos::ErrorEnum::eFailed));
    EXPECT_CALL(mCertHandler, GetStorageIDs).Times(0);

    EXPECT_TRUE(mProvisionManager.StartProvisioning("password").Is(aos::ErrorEnum::eFailed));

    EXPECT_CALL(mCallback, OnStartProvisioning).WillOnce(Return(aos::ErrorEnum::eNone));
    EXPECT_CALL(mCertHandler, GetStorageIDs).WillOnce(Return(aos::ErrorEnum::eFailed));
    EXPECT_CALL(mCertHandler, Clear).Times(0);

    EXPECT_TRUE(mProvisionManager.StartProvisioning("password").Is(aos::ErrorEnum::eFailed));

    EXPECT_CALL(mCallback, OnStartProvisioning).WillOnce(Return(aos::ErrorEnum::eNone));
    EXPECT_CALL(mCertHandler, GetStorageIDs)
        .WillOnce(DoAll(SetArgReferee<0>(storageIDs), Return(aos::ErrorEnum::eNone)));
    EXPECT_CALL(mCertHandler, Clear).WillOnce(Return(aos::ErrorEnum::eNone));
    EXPECT_CALL(mCertHandler, SetOwner).WillOnce(Return(aos::ErrorEnum::eNone));
    EXPECT_CALL(mCertHandler, GetModuleConfig)
        .WillOnce(Return(aos::RetWithError<certhandler::ModuleConfig>({}, aos::ErrorEnum::eNotFound)));
    EXPECT_CALL(mCallback, OnEncryptDisk).Times(0);

    EXPECT_TRUE(mProvisionManager.StartProvisioning("password").Is(aos::ErrorEnum::eNotFound));
}

TEST_F(ProvisionManagerTest, GetCertKeyStorageIDsErrors)
{
    EXPECT_CALL(mCertHandler, GetStorageIDs).WillOnce(Return(aos::ErrorEnum::eFailed));

    EXPECT_TRUE(mProvisionManager.GetCertKeyStorageIDs().mError.Is(aos::ErrorEnum::eFailed));

    StorageIDs storageIDs;

    storageIDs.EmplaceBack("storageID1");

    EXPECT_CALL(mCertHandler, GetStorageIDs)
        .WillOnce(DoAll(SetArgReferee<0>(storageIDs), Return(aos::ErrorEnum::eNone)));
    EXPECT_CALL(mCertHandler, GetModuleConfig)
        .WillOnce(Return(aos::RetWithError<certhandler::ModuleConfig>({}, aos::ErrorEnum::eNotFound)));

    EXPECT_TRUE(mProvisionManager.GetCertKeyStorageIDs().mError.Is(aos::ErrorEnum::eNotFound));
}
