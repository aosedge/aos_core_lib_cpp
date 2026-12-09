/*
 * Copyright (C) 2023 Renesas Electronics Corporation.
 * Copyright (C) 2023 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <algorithm>
#include <cstdlib>

#include <gmock/gmock.h>

#include <core/common/tests/crypto/providers/cryptofactory.hpp>
#include <core/common/tests/crypto/softhsmenv.hpp>
#include <core/common/tests/mocks/certprovidermock.hpp>
#include <core/common/tests/stubs/testallocator.hpp>
#include <core/common/tests/utils/log.hpp>
#include <core/common/tools/fs.hpp>
#include <core/common/tools/heapallocator.hpp>
#include <core/iam/certhandler/certhandler.hpp>
#include <core/iam/certhandler/certmodules/pkcs11/pkcs11.hpp>
#include <core/iam/tests/stubs/certhandlerstub.hpp>

namespace aos::iam::certhandler {
using namespace testing;
using aos::tests::TestAllocator;

/***********************************************************************************************************************
 * Suite
 **********************************************************************************************************************/

class CerthandlerTest : public Test {
protected:
    void SetUp() override
    {
        tests::utils::InitLog();

        ASSERT_TRUE(mCryptoFactory.Init(mAllocator).IsNone());
        mCryptoProvider = &mCryptoFactory.GetCryptoProvider();

        mCertHandler = MakeShared<CertHandler>(&mAllocator, mAllocator);
        ASSERT_TRUE(mCertHandler);
        ASSERT_TRUE(mSOFTHSMEnv.Init(mAllocator, "", "certhanler-integr-tests").IsNone());

        // token is recreated for each test, so start without a stale user PIN file
        fs::Remove(GetPKCS11ModuleConfig().mUserPINPath);
    }

    // Default parameters
    static constexpr auto cPIN = "admin";

    // Helper functions

    void RegisterPKCS11Module(const String& name, crypto::KeyType keyType = crypto::KeyTypeEnum::eRSA,
        CertModuleTypeEnum certModuleType = CertModuleTypeEnum::eCertKeyPair)
    {
        ASSERT_TRUE(mPKCS11Modules.EmplaceBack().IsNone());
        ASSERT_TRUE(mCertModules.EmplaceBack().IsNone());

        auto& pkcs11Module = mPKCS11Modules.Back();
        auto& certModule   = mCertModules.Back();

        ASSERT_TRUE(
            pkcs11Module.Init(mAllocator, name, GetPKCS11ModuleConfig(), mSOFTHSMEnv.GetManager(), *mCryptoProvider)
                .IsNone());
        ASSERT_TRUE(certModule
                        .Init(mAllocator, name, GetCertModuleConfig(keyType, certModuleType), *mCryptoProvider,
                            pkcs11Module, mStorage)
                        .IsNone());

        ASSERT_TRUE(mCertHandler->RegisterModule(certModule).IsNone());
    }

    ModuleConfig GetCertModuleConfig(
        crypto::KeyType keyType, CertModuleTypeEnum certModuleType = CertModuleTypeEnum::eCertKeyPair)
    {
        ModuleConfig config;

        config.mKeyType         = keyType;
        config.mMaxCertificates = certModuleType == CertModuleTypeEnum::eRootCerts ? 2 * crypto::cMaxNumRootCerts : 2;
        config.mExtendedKeyUsage.EmplaceBack(ExtendedKeyUsageEnum::eClientAuth);
        config.mAlternativeNames.EmplaceBack("epam.com");
        config.mAlternativeNames.EmplaceBack("www.epam.com");
        config.mSkipValidation = false;
        config.mCertType       = certModuleType;

        return config;
    }

    PKCS11ModuleConfig GetPKCS11ModuleConfig()
    {
        PKCS11ModuleConfig config;

        config.mLibrary         = SOFTHSM2_LIB;
        config.mSlotID          = mSOFTHSMEnv.GetSlotID();
        config.mUserPINPath     = CERTIFICATES_DIR "/pin.txt";
        config.mModulePathInURL = true;
        config.mUID             = 42;
        config.mGID             = 0;

        return config;
    }

    // mAllocator must be declared (and therefore destroyed) after any member that allocates from it, since
    // members are destroyed in reverse declaration order.
    HeapAllocator mAllocator;

    // Service providers
    crypto::DefaultCryptoFactory mCryptoFactory;
    crypto::CryptoProviderItf*   mCryptoProvider = nullptr;
    test::SoftHSMEnv             mSOFTHSMEnv;
    StorageStub                  mStorage;

    // Modules
    static constexpr auto                       cMaxModulesCount = 3;
    StaticArray<PKCS11Module, cMaxModulesCount> mPKCS11Modules;
    StaticArray<CertModule, cMaxModulesCount>   mCertModules;

    // Certificate handler
    SharedPtr<CertHandler> mCertHandler;
};

/***********************************************************************************************************************
 * Statics
 **********************************************************************************************************************/

template <typename T, typename U>
void CheckArray(const Array<T>& actual, const std::initializer_list<U>& expected)
{
    EXPECT_THAT(std::vector<T>(actual.begin(), actual.end()), ElementsAreArray(expected));
}

Error FindCertificates(test::SoftHSMEnv& pkcs11Env, Array<pkcs11::ObjectHandle>& objects)
{
    Error                             err;
    SharedPtr<pkcs11::SessionContext> session;

    Tie(session, err) = pkcs11Env.OpenUserSession("", false);
    if (!err.IsNone()) {
        return err;
    }

    CK_OBJECT_CLASS                         certClass = CKO_CERTIFICATE;
    StaticArray<pkcs11::ObjectAttribute, 1> attr;

    attr.EmplaceBack(CKA_CLASS, Array<uint8_t>(reinterpret_cast<uint8_t*>(&certClass), sizeof(certClass)));

    return session->FindObjects(attr, objects);
}

Error FindAllObjects(test::SoftHSMEnv& pkcs11Env, Array<pkcs11::ObjectHandle>& objects)
{
    Error                             err;
    SharedPtr<pkcs11::SessionContext> session;

    Tie(session, err) = pkcs11Env.OpenUserSession("", false);
    if (!err.IsNone()) {
        return err;
    }

    auto empty = Array<pkcs11::ObjectAttribute>(nullptr, 0);

    return session->FindObjects(empty, objects);
}

Error FindDataObjects(test::SoftHSMEnv& pkcs11Env, Array<pkcs11::ObjectHandle>& objects)
{
    Error                             err;
    SharedPtr<pkcs11::SessionContext> session;

    Tie(session, err) = pkcs11Env.OpenUserSession("", false);
    if (!err.IsNone()) {
        return err;
    }

    CK_OBJECT_CLASS                         dataClass = CKO_DATA;
    StaticArray<pkcs11::ObjectAttribute, 1> attr;

    attr.EmplaceBack(CKA_CLASS, Array<uint8_t>(reinterpret_cast<uint8_t*>(&dataClass), sizeof(dataClass)));

    return session->FindObjects(attr, objects);
}

Error FindDataObjects(test::SoftHSMEnv& pkcs11Env, const String& label, Array<pkcs11::ObjectHandle>& objects)
{
    Error                             err;
    SharedPtr<pkcs11::SessionContext> session;

    Tie(session, err) = pkcs11Env.OpenUserSession("", false);
    if (!err.IsNone()) {
        return err;
    }

    CK_OBJECT_CLASS                         dataClass = CKO_DATA;
    StaticArray<pkcs11::ObjectAttribute, 2> attr;

    attr.EmplaceBack(CKA_CLASS, Array<uint8_t>(reinterpret_cast<uint8_t*>(&dataClass), sizeof(dataClass)));
    attr.EmplaceBack(CKA_LABEL, label.AsByteArray());

    return session->FindObjects(attr, objects);
}

// Creates data object the same way as PKCS11Module does, to emulate interrupted operations.
Error CreateDataObject(test::SoftHSMEnv& pkcs11Env, const String& label, const String& value)
{
    Error                             err;
    SharedPtr<pkcs11::SessionContext> session;

    Tie(session, err) = pkcs11Env.OpenUserSession("", false);
    if (!err.IsNone()) {
        return err;
    }

    CK_OBJECT_CLASS dataClass = CKO_DATA;
    CK_BBOOL        isTrue    = CK_TRUE;

    StaticArray<pkcs11::ObjectAttribute, 6> templ;

    templ.EmplaceBack(CKA_CLASS, Array<uint8_t>(reinterpret_cast<uint8_t*>(&dataClass), sizeof(dataClass)));
    templ.EmplaceBack(CKA_TOKEN, Array<uint8_t>(&isTrue, sizeof(isTrue)));
    templ.EmplaceBack(CKA_PRIVATE, Array<uint8_t>(&isTrue, sizeof(isTrue)));
    templ.EmplaceBack(CKA_APPLICATION, String("aos").AsByteArray());
    templ.EmplaceBack(CKA_LABEL, label.AsByteArray());
    templ.EmplaceBack(CKA_VALUE, value.AsByteArray());

    return session->CreateObject(templ).mError;
}

class EnvGuard {
public:
    EnvGuard(const char* name, const char* value)
        : mName(name)
    {
        setenv(name, value, 1);
    }

    ~EnvGuard() { unsetenv(mName); }

private:
    const char* mName;
};

RetWithError<StaticString<pkcs11::cPINLen>> ReadPIN(const String& file)
{
    StaticString<pkcs11::cPINLen> pin;

    auto err = fs::ReadFileToString(file, pin);

    return {pin, err};
}

void ApplyCertificate(
    CertHandler& handler, crypto::x509::ProviderItf& cryptoProvider, const String& storageID, const String& pin)
{
    StaticString<crypto::cCSRPEMLen> csr;
    ASSERT_TRUE(handler.CreateKey(storageID, "Aos Core", pin, csr).IsNone());

    // create certificate from CSR, CA priv key, CA cert
    StaticString<crypto::cPrivKeyPEMLen> caKey;
    ASSERT_TRUE(fs::ReadFileToString(CERTIFICATES_DIR "/ca.key", caKey).IsNone());

    StaticString<crypto::cCertPEMLen> caCert;
    ASSERT_TRUE(fs::ReadFileToString(CERTIFICATES_DIR "/ca.pem", caCert).IsNone());

    uint64_t serialNum = 0x333333;
    auto     serial    = Array<uint8_t>(reinterpret_cast<uint8_t*>(&serialNum), sizeof(serialNum));
    StaticString<crypto::cCertPEMLen> clientCertChain;

    ASSERT_TRUE(cryptoProvider.CreateClientCert(csr, caKey, caCert, serial, clientCertChain).IsNone());

    // add CA cert to the chain
    clientCertChain.Append(caCert);

    // apply client certificate
    CertInfo certInfo;

    // fs::WriteStringToFile(CERTIFICATES_DIR "/client-out.pem", clientCertChain, 0666);
    ASSERT_TRUE(handler.ApplyCertificate(storageID, clientCertChain, certInfo).IsNone());
    EXPECT_EQ(certInfo.mSerial, serial);
}

/***********************************************************************************************************************
 * Tests
 **********************************************************************************************************************/

TEST_F(CerthandlerTest, GetStorageIDs)
{
    RegisterPKCS11Module("iam");
    RegisterPKCS11Module("sm");

    StaticArray<StaticString<cStorageIDLen>, cMaxModulesCount> storageIDs;

    ASSERT_TRUE(mCertHandler->GetStorageIDs(storageIDs).IsNone());

    CheckArray(storageIDs, {"iam", "sm"});
}

TEST_F(CerthandlerTest, GetModuleConfig)
{
    RegisterPKCS11Module("iam");
    RegisterPKCS11Module("sm", crypto::KeyTypeEnum::eRSA, CertModuleTypeEnum::eSelfSigned);

    EXPECT_EQ(mCertHandler->GetModuleConfig("iam"),
        RetWithError<ModuleConfig>(GetCertModuleConfig(crypto::KeyTypeEnum::eRSA)));
    EXPECT_EQ(mCertHandler->GetModuleConfig("sm"),
        RetWithError<ModuleConfig>(GetCertModuleConfig(crypto::KeyTypeEnum::eRSA, CertModuleTypeEnum::eSelfSigned)));
}

TEST_F(CerthandlerTest, ModuleConfigEquality)
{
    const auto base = GetCertModuleConfig(crypto::KeyTypeEnum::eRSA);

    EXPECT_EQ(base, base);
    EXPECT_FALSE(base != base);

    auto other     = base;
    other.mKeyType = crypto::KeyTypeEnum::eECDSA;
    EXPECT_NE(base, other);

    other                  = base;
    other.mMaxCertificates = base.mMaxCertificates + 1;
    EXPECT_NE(base, other);

    other = base;
    other.mExtendedKeyUsage.Clear();
    other.mExtendedKeyUsage.EmplaceBack(ExtendedKeyUsageEnum::eServerAuth);
    EXPECT_NE(base, other);

    other = base;
    other.mAlternativeNames.Clear();
    other.mAlternativeNames.EmplaceBack("other.example");
    EXPECT_NE(base, other);

    other                 = base;
    other.mSkipValidation = !base.mSkipValidation;
    EXPECT_NE(base, other);

    other           = base;
    other.mCertType = CertModuleTypeEnum::eRootCerts;
    EXPECT_NE(base, other);
}

TEST_F(CerthandlerTest, SetOwner)
{
    RegisterPKCS11Module("iam");

    ASSERT_TRUE(mCertHandler->SetOwner("iam", cPIN).IsNone());
}

TEST_F(CerthandlerTest, CreateKey)
{
    RegisterPKCS11Module("iam");
    ASSERT_TRUE(mCertHandler->SetOwner("iam", cPIN).IsNone());

    StaticString<crypto::cCSRPEMLen> csr;
    ASSERT_TRUE(mCertHandler->CreateKey("iam", "Aos Core", cPIN, csr).IsNone());

    ASSERT_TRUE(mCryptoFactory.VerifyCSR(csr.CStr()));
}

TEST_F(CerthandlerTest, CreateKeyECDSA)
{
    StaticString<crypto::cCSRPEMLen> csr;

    RegisterPKCS11Module("iam", crypto::KeyTypeEnum::eECDSA);
    ASSERT_TRUE(mCertHandler->SetOwner("iam", cPIN).IsNone());

    auto key = mPKCS11Modules[0].CreateKey(cPIN, crypto::KeyTypeEnum::eECDSA);
    EXPECT_EQ(key, RetWithError<SharedPtr<crypto::PrivateKeyItf>>(key.mValue, ErrorEnum::eNone));

    ASSERT_TRUE(mCertHandler->CreateKey("iam", "Aos Core", cPIN, csr).IsNone());
    ASSERT_TRUE(mCryptoFactory.VerifyCSR(csr.CStr()));
}

TEST_F(CerthandlerTest, CreateKeyUnsupportedAlgorithm)
{
    const crypto::KeyType unsupported {static_cast<crypto::KeyTypeEnum>(0x7F)};

    RegisterPKCS11Module("iam");
    ASSERT_TRUE(mCertHandler->SetOwner("iam", cPIN).IsNone());

    EXPECT_EQ(mPKCS11Modules[0].CreateKey(cPIN, unsupported),
        RetWithError<SharedPtr<crypto::PrivateKeyItf>>(nullptr, ErrorEnum::eNotSupported));
}

TEST_F(CerthandlerTest, CreateKeyEvictsOldestPendingKey)
{
    RegisterPKCS11Module("iam");
    ASSERT_TRUE(mCertHandler->SetOwner("iam", cPIN).IsNone());

    for (size_t i = 0; i < cCertsPerModule + 1; ++i) {
        auto key = mPKCS11Modules[0].CreateKey(cPIN, crypto::KeyTypeEnum::eRSA);
        EXPECT_EQ(key, RetWithError<SharedPtr<crypto::PrivateKeyItf>>(key.mValue, ErrorEnum::eNone)) << i;
    }
}

TEST_F(CerthandlerTest, PKCS11CreateKeyBranchesDirect)
{
    PKCS11Module          module;
    const crypto::KeyType unsupported {static_cast<crypto::KeyTypeEnum>(0x7F)};

    ASSERT_TRUE(
        module.Init(mAllocator, "pkcs11-direct", GetPKCS11ModuleConfig(), mSOFTHSMEnv.GetManager(), *mCryptoProvider)
            .IsNone());
    ASSERT_TRUE(module.SetOwner(cPIN).IsNone());

    auto ecdsaKey = module.CreateKey(cPIN, crypto::KeyTypeEnum::eECDSA);
    EXPECT_EQ(ecdsaKey, RetWithError<SharedPtr<crypto::PrivateKeyItf>>(ecdsaKey.mValue, ErrorEnum::eNone));

    EXPECT_EQ(module.CreateKey(cPIN, unsupported),
        RetWithError<SharedPtr<crypto::PrivateKeyItf>>(nullptr, ErrorEnum::eNotSupported));

    for (size_t i = 0; i < cCertsPerModule + 1; ++i) {
        auto key = module.CreateKey(cPIN, crypto::KeyTypeEnum::eRSA);
        EXPECT_EQ(key, RetWithError<SharedPtr<crypto::PrivateKeyItf>>(key.mValue, ErrorEnum::eNone)) << i;
    }
}

TEST_F(CerthandlerTest, PKCS11InitByTokenLabel)
{
    PKCS11Module module;
    auto         config = GetPKCS11ModuleConfig();

    RegisterPKCS11Module("iam");
    ASSERT_TRUE(mCertHandler->SetOwner("iam", cPIN).IsNone());

    config.mSlotID.Reset();
    config.mTokenLabel = "aos";

    ASSERT_TRUE(module.Init(mAllocator, "by-label", config, mSOFTHSMEnv.GetManager(), *mCryptoProvider).IsNone());
}

TEST_F(CerthandlerTest, PKCS11InitFindsFreeSlot)
{
    PKCS11Module module;
    auto         config = GetPKCS11ModuleConfig();

    config.mSlotID.Reset();

    ASSERT_TRUE(module.Init(mAllocator, "free-slot", config, mSOFTHSMEnv.GetManager(), *mCryptoProvider).IsNone());
}

TEST_F(CerthandlerTest, PKCS11InitByTokenLabelFailsNoMemory)
{
    TestAllocator alloc;
    PKCS11Module  module;
    auto          config = GetPKCS11ModuleConfig();

    RegisterPKCS11Module("iam");
    ASSERT_TRUE(mCertHandler->SetOwner("iam", cPIN).IsNone());

    alloc.FailAll();
    config.mSlotID.Reset();
    config.mTokenLabel = "aos";

    ASSERT_TRUE(module.Init(alloc, "by-label-oom", config, mSOFTHSMEnv.GetManager(), *mCryptoProvider)
                    .Is(ErrorEnum::eNoMemory));
}

TEST_F(CerthandlerTest, PKCS11InitRejectsMultipleSlotSelectors)
{
    PKCS11Module module;
    auto         config = GetPKCS11ModuleConfig();

    config.mTokenLabel = "aos";

    ASSERT_TRUE(module.Init(mAllocator, "bad-config", config, mSOFTHSMEnv.GetManager(), *mCryptoProvider)
                    .Is(ErrorEnum::eInvalidArgument));
}

TEST_F(CerthandlerTest, PKCS11InitBySlotIndex)
{
    PKCS11Module module;
    auto         config = GetPKCS11ModuleConfig();

    config.mSlotID.Reset();
    config.mSlotIndex.SetValue(0);

    ASSERT_TRUE(module.Init(mAllocator, "by-index", config, mSOFTHSMEnv.GetManager(), *mCryptoProvider).IsNone());
}

TEST_F(CerthandlerTest, PKCS11InitRejectsInvalidSlotIndex)
{
    PKCS11Module module;
    auto         config = GetPKCS11ModuleConfig();

    config.mSlotID.Reset();
    config.mSlotIndex.SetValue(9999);

    ASSERT_TRUE(module.Init(mAllocator, "bad-index", config, mSOFTHSMEnv.GetManager(), *mCryptoProvider)
                    .Is(ErrorEnum::eInvalidArgument));
}

TEST_F(CerthandlerTest, PKCS11ClearFailsWithoutMemory)
{
    TestAllocator alloc;
    PKCS11Module  module;
    bool          hitClearOOM = false;

    ASSERT_TRUE(
        module.Init(alloc, "oom-clear", GetPKCS11ModuleConfig(), mSOFTHSMEnv.GetManager(), *mCryptoProvider).IsNone());
    ASSERT_TRUE(module.SetOwner(cPIN).IsNone());

    alloc.FailAll();

    ASSERT_TRUE(module.Clear().Is(ErrorEnum::eNoMemory));

    for (size_t n = 1; n <= 4; ++n) {
        alloc.FailAt(n, TestAllocator::cUnlimited);

        if (module.Clear().Is(ErrorEnum::eNoMemory)) {
            hitClearOOM = true;
            break;
        }
    }

    ASSERT_TRUE(hitClearOOM);
}

TEST_F(CerthandlerTest, PKCS11AddAndRemoveCert)
{
    PKCS11Module                              module;
    StaticString<crypto::cCertPEMLen>         caCertPem;
    StaticArray<crypto::x509::Certificate, 1> certs;
    CertInfo                                  info;

    ASSERT_TRUE(module.Init(mAllocator, "add-cert", GetPKCS11ModuleConfig(), mSOFTHSMEnv.GetManager(), *mCryptoProvider)
                    .IsNone());
    ASSERT_TRUE(module.SetOwner(cPIN).IsNone());

    ASSERT_TRUE(fs::ReadFileToString(CERTIFICATES_DIR "/ca.pem", caCertPem).IsNone());
    ASSERT_TRUE(mCryptoProvider->PEMToX509Certs(caCertPem, certs).IsNone());
    ASSERT_EQ(certs.Size(), 1);

    ASSERT_TRUE(module.AddCert(certs[0], "", info).IsNone());
    EXPECT_FALSE(info.mCertURL.IsEmpty());

    ASSERT_TRUE(module.RemoveCert(info.mCertURL, "").IsNone());
}

TEST_F(CerthandlerTest, PKCS11AddCertFailsWhenNotOwned)
{
    PKCS11Module                              module;
    StaticString<crypto::cCertPEMLen>         caCertPem;
    StaticArray<crypto::x509::Certificate, 1> certs;
    CertInfo                                  info;

    ASSERT_TRUE(
        module.Init(mAllocator, "add-unowned", GetPKCS11ModuleConfig(), mSOFTHSMEnv.GetManager(), *mCryptoProvider)
            .IsNone());

    ASSERT_TRUE(fs::ReadFileToString(CERTIFICATES_DIR "/ca.pem", caCertPem).IsNone());
    ASSERT_TRUE(mCryptoProvider->PEMToX509Certs(caCertPem, certs).IsNone());

    ASSERT_FALSE(module.AddCert(certs[0], "", info).IsNone());
}

TEST_F(CerthandlerTest, PKCS11AddCertFailsCreateURLOOM)
{
    TestAllocator                             alloc;
    PKCS11Module                              module;
    StaticString<crypto::cCertPEMLen>         caCertPem;
    StaticArray<crypto::x509::Certificate, 1> certs;
    bool                                      hitOOM = false;

    ASSERT_TRUE(
        module.Init(alloc, "add-oom", GetPKCS11ModuleConfig(), mSOFTHSMEnv.GetManager(), *mCryptoProvider).IsNone());
    ASSERT_TRUE(module.SetOwner(cPIN).IsNone());

    ASSERT_TRUE(fs::ReadFileToString(CERTIFICATES_DIR "/ca.pem", caCertPem).IsNone());
    ASSERT_TRUE(mCryptoProvider->PEMToX509Certs(caCertPem, certs).IsNone());

    for (size_t n = 0; n <= 8; ++n) {
        alloc.FailAt(n, TestAllocator::cUnlimited);

        CertInfo info;
        if (module.AddCert(certs[0], "", info).Is(ErrorEnum::eNoMemory)) {
            hitOOM = true;
            break;
        }
    }

    ASSERT_TRUE(hitOOM);
}

TEST_F(CerthandlerTest, PKCS11ValidateRootWhenNotOwned)
{
    PKCS11Module                           module;
    StaticArray<CertInfo, cCertsPerModule> validCerts;

    ASSERT_TRUE(
        module.Init(mAllocator, "root-unowned", GetPKCS11ModuleConfig(), mSOFTHSMEnv.GetManager(), *mCryptoProvider)
            .IsNone());

    ASSERT_TRUE(module.ValidateRootCertificates(validCerts).IsNone());
    EXPECT_TRUE(validCerts.IsEmpty());
}

TEST_F(CerthandlerTest, PKCS11ValidateRootFailsWrongPIN)
{
    PKCS11Module                           owner;
    PKCS11Module                           module;
    StaticArray<CertInfo, cCertsPerModule> validCerts;

    ASSERT_TRUE(owner.Init(mAllocator, "root-pin", GetPKCS11ModuleConfig(), mSOFTHSMEnv.GetManager(), *mCryptoProvider)
                    .IsNone());
    ASSERT_TRUE(owner.SetOwner(cPIN).IsNone());

    ASSERT_TRUE(fs::WriteStringToFile(GetPKCS11ModuleConfig().mUserPINPath, "wrong-pin", 0600).IsNone());

    ASSERT_TRUE(module.Init(mAllocator, "root-pin", GetPKCS11ModuleConfig(), mSOFTHSMEnv.GetManager(), *mCryptoProvider)
                    .IsNone());

    ASSERT_FALSE(module.ValidateRootCertificates(validCerts).IsNone());
}

TEST_F(CerthandlerTest, PKCS11ValidateRootFailsWithoutMemory)
{
    TestAllocator                             alloc;
    PKCS11Module                              module;
    StaticString<crypto::cCertPEMLen>         caCertPem;
    StaticArray<crypto::x509::Certificate, 1> certs;
    CertInfo                                  info;
    bool                                      hitOOM = false;

    ASSERT_TRUE(
        module.Init(alloc, "root-oom", GetPKCS11ModuleConfig(), mSOFTHSMEnv.GetManager(), *mCryptoProvider).IsNone());
    ASSERT_TRUE(module.SetOwner(cPIN).IsNone());

    ASSERT_TRUE(fs::ReadFileToString(CERTIFICATES_DIR "/ca.pem", caCertPem).IsNone());
    ASSERT_TRUE(mCryptoProvider->PEMToX509Certs(caCertPem, certs).IsNone());

    ASSERT_TRUE(module.AddCert(certs[0], "", info).IsNone());

    for (size_t n = 0; n <= 8; ++n) {
        alloc.FailAt(n, TestAllocator::cUnlimited);

        StaticArray<CertInfo, cCertsPerModule> validCerts;
        if (module.ValidateRootCertificates(validCerts).Is(ErrorEnum::eNoMemory)) {
            hitOOM = true;
            break;
        }
    }

    ASSERT_TRUE(hitOOM);
}

TEST_F(CerthandlerTest, PKCS11ValidateRootFailsWhenResultFull)
{
    PKCS11Module                              module;
    StaticString<crypto::cCertPEMLen>         caCertPem;
    StaticArray<crypto::x509::Certificate, 1> certs;
    CertInfo                                  info;
    StaticArray<CertInfo, 1>                  validCerts;

    ASSERT_TRUE(
        module.Init(mAllocator, "root-full", GetPKCS11ModuleConfig(), mSOFTHSMEnv.GetManager(), *mCryptoProvider)
            .IsNone());
    ASSERT_TRUE(module.SetOwner(cPIN).IsNone());

    ASSERT_TRUE(fs::ReadFileToString(CERTIFICATES_DIR "/ca.pem", caCertPem).IsNone());
    ASSERT_TRUE(mCryptoProvider->PEMToX509Certs(caCertPem, certs).IsNone());

    ASSERT_TRUE(module.AddCert(certs[0], "", info).IsNone());
    ASSERT_TRUE(validCerts.EmplaceBack().IsNone());

    ASSERT_TRUE(module.ValidateRootCertificates(validCerts).Is(ErrorEnum::eNoMemory));
}

TEST_F(CerthandlerTest, PKCS11ApplyCertWithoutPendingKey)
{
    PKCS11Module                              module;
    StaticString<crypto::cCertPEMLen>         caCertPem;
    StaticArray<crypto::x509::Certificate, 1> certs;
    CertInfo                                  info;
    StaticString<pkcs11::cPINLen>             password;

    ASSERT_TRUE(
        module.Init(mAllocator, "apply-nokey", GetPKCS11ModuleConfig(), mSOFTHSMEnv.GetManager(), *mCryptoProvider)
            .IsNone());
    ASSERT_TRUE(module.SetOwner(cPIN).IsNone());

    ASSERT_TRUE(fs::ReadFileToString(CERTIFICATES_DIR "/ca.pem", caCertPem).IsNone());
    ASSERT_TRUE(mCryptoProvider->PEMToX509Certs(caCertPem, certs).IsNone());

    ASSERT_TRUE(module.ApplyCert(certs, info, password).Is(ErrorEnum::eNotFound));
}

TEST_F(CerthandlerTest, PKCS11RemoveCertBadURL)
{
    PKCS11Module module;

    ASSERT_TRUE(
        module.Init(mAllocator, "rm-bad-url", GetPKCS11ModuleConfig(), mSOFTHSMEnv.GetManager(), *mCryptoProvider)
            .IsNone());
    ASSERT_TRUE(module.SetOwner(cPIN).IsNone());

    ASSERT_FALSE(module.RemoveCert("not-a-pkcs11-url", "").IsNone());
    ASSERT_FALSE(module.RemoveKey("not-a-pkcs11-url", "").IsNone());
}

TEST_F(CerthandlerTest, PKCS11InitRejectsEmptyUserPINPath)
{
    PKCS11Module module;
    auto         config = GetPKCS11ModuleConfig();

    config.mUserPINPath.Clear();

    ASSERT_TRUE(module.Init(mAllocator, "no-pin-path", config, mSOFTHSMEnv.GetManager(), *mCryptoProvider)
                    .Is(ErrorEnum::eInvalidArgument));
}

TEST_F(CerthandlerTest, PKCS11InitRejectsBadLibrary)
{
    PKCS11Module module;
    auto         config = GetPKCS11ModuleConfig();

    config.mLibrary = "/nonexistent/libpkcs11.so";

    ASSERT_TRUE(module.Init(mAllocator, "bad-lib", config, mSOFTHSMEnv.GetManager(), *mCryptoProvider)
                    .Is(ErrorEnum::eInvalidArgument));
}

TEST_F(CerthandlerTest, PKCS11ClearWhenNotOwned)
{
    PKCS11Module module;

    ASSERT_TRUE(
        module.Init(mAllocator, "not-owned", GetPKCS11ModuleConfig(), mSOFTHSMEnv.GetManager(), *mCryptoProvider)
            .IsNone());

    ASSERT_TRUE(module.Clear().IsNone());
}

TEST_F(CerthandlerTest, PKCS11DataWhenNotOwned)
{
    PKCS11Module     module;
    StaticString<32> value;

    ASSERT_TRUE(
        module.Init(mAllocator, "not-owned", GetPKCS11ModuleConfig(), mSOFTHSMEnv.GetManager(), *mCryptoProvider)
            .IsNone());

    EXPECT_TRUE(module.GetData("nodestate", value).Is(ErrorEnum::eNotFound));
    EXPECT_TRUE(module.SetData("nodestate", "attached").Is(ErrorEnum::eWrongState));
    EXPECT_TRUE(module.RemoveData("nodestate").IsNone());
}

TEST_F(CerthandlerTest, PKCS11Data)
{
    PKCS11Module                         module;
    StaticString<32>                     value;
    StaticArray<pkcs11::ObjectHandle, 4> handles;

    ASSERT_TRUE(
        module.Init(mAllocator, "iam", GetPKCS11ModuleConfig(), mSOFTHSMEnv.GetManager(), *mCryptoProvider).IsNone());
    ASSERT_TRUE(module.SetOwner(cPIN).IsNone());

    EXPECT_TRUE(module.GetData("nodestate", value).Is(ErrorEnum::eNotFound));

    // create

    ASSERT_TRUE(module.SetData("nodestate", "attached").IsNone());
    ASSERT_TRUE(module.GetData("nodestate", value).IsNone());
    EXPECT_EQ(value, "attached");

    // replace

    ASSERT_TRUE(module.SetData("nodestate", "paused").IsNone());
    ASSERT_TRUE(module.GetData("nodestate", value).IsNone());
    EXPECT_EQ(value, "paused");

    ASSERT_TRUE(FindDataObjects(mSOFTHSMEnv, handles).IsNone());
    ASSERT_EQ(handles.Size(), 1);

    // check attributes

    {
        auto [session, err] = mSOFTHSMEnv.OpenUserSession("", false);
        ASSERT_TRUE(err.IsNone());

        CK_BBOOL                              isToken = CK_FALSE, isPrivate = CK_FALSE;
        StaticArray<uint8_t, 16>              application, label;
        StaticArray<pkcs11::AttributeType, 4> types;
        StaticArray<Array<uint8_t>, 4>        values;

        ASSERT_TRUE(application.Resize(application.MaxSize()).IsNone());
        ASSERT_TRUE(label.Resize(label.MaxSize()).IsNone());

        types.PushBack(CKA_TOKEN);
        types.PushBack(CKA_PRIVATE);
        types.PushBack(CKA_APPLICATION);
        types.PushBack(CKA_LABEL);
        values.PushBack(Array<uint8_t>(&isToken, sizeof(isToken)));
        values.PushBack(Array<uint8_t>(&isPrivate, sizeof(isPrivate)));
        values.PushBack(application);
        values.PushBack(label);

        ASSERT_TRUE(session->GetAttributeValues(handles[0], types, values).IsNone());

        EXPECT_EQ(isToken, CK_TRUE);
        EXPECT_EQ(isPrivate, CK_TRUE);
        EXPECT_EQ(values[2], String("aos").AsByteArray());
        EXPECT_EQ(values[3], String("nodestate").AsByteArray());
    }

    // other label

    EXPECT_TRUE(module.GetData("other", value).Is(ErrorEnum::eNotFound));
    EXPECT_TRUE(module.RemoveData("other").IsNone());

    // too long value

    StaticString<AOS_CONFIG_CERTMODULE_PKCS11_DATA_LEN + 1> longValue;

    ASSERT_TRUE(longValue.Resize(longValue.MaxSize()).IsNone());
    EXPECT_TRUE(module.SetData("nodestate", longValue).Is(ErrorEnum::eNoMemory));

    // data objects are not reported as invalid certificates or keys

    StaticArray<StaticString<cURLLen>, 2> invalidCerts, invalidKeys;
    StaticArray<CertInfo, 2>              validCerts;

    ASSERT_TRUE(module.ValidateKeysCertificates(invalidCerts, invalidKeys, validCerts).IsNone());
    EXPECT_TRUE(invalidCerts.IsEmpty());
    EXPECT_TRUE(invalidKeys.IsEmpty());

    // remove

    ASSERT_TRUE(module.RemoveData("nodestate").IsNone());
    EXPECT_TRUE(module.GetData("nodestate", value).Is(ErrorEnum::eNotFound));
    EXPECT_TRUE(FindDataObjects(mSOFTHSMEnv, handles).Is(ErrorEnum::eNotFound));
    EXPECT_TRUE(module.RemoveData("nodestate").IsNone());
}

TEST_F(CerthandlerTest, PKCS11DataInterruptedBeforeOldObjectDestroyed)
{
    PKCS11Module                         module;
    StaticString<32>                     value;
    StaticArray<pkcs11::ObjectHandle, 4> handles;

    ASSERT_TRUE(
        module.Init(mAllocator, "iam", GetPKCS11ModuleConfig(), mSOFTHSMEnv.GetManager(), *mCryptoProvider).IsNone());
    ASSERT_TRUE(module.SetOwner(cPIN).IsNone());

    ASSERT_TRUE(module.SetData("nodestate", "attached").IsNone());

    // new object is created, but the old one is not destroyed yet
    ASSERT_TRUE(CreateDataObject(mSOFTHSMEnv, "nodestate.new", "paused").IsNone());

    ASSERT_TRUE(module.GetData("nodestate", value).IsNone());
    EXPECT_EQ(value, "attached");

    ASSERT_TRUE(FindDataObjects(mSOFTHSMEnv, handles).IsNone());
    EXPECT_EQ(handles.Size(), 2);

    // the next SetData removes the stale temporary object
    ASSERT_TRUE(module.SetData("nodestate", "provisioned").IsNone());
    ASSERT_TRUE(module.GetData("nodestate", value).IsNone());
    EXPECT_EQ(value, "provisioned");

    ASSERT_TRUE(FindDataObjects(mSOFTHSMEnv, handles).IsNone());
    EXPECT_EQ(handles.Size(), 1);

    ASSERT_TRUE(FindDataObjects(mSOFTHSMEnv, "nodestate", handles).IsNone());
    EXPECT_EQ(handles.Size(), 1);
}

TEST_F(CerthandlerTest, PKCS11DataInterruptedAfterOldObjectDestroyed)
{
    PKCS11Module                         module;
    StaticString<32>                     value;
    StaticArray<pkcs11::ObjectHandle, 4> handles;

    ASSERT_TRUE(
        module.Init(mAllocator, "iam", GetPKCS11ModuleConfig(), mSOFTHSMEnv.GetManager(), *mCryptoProvider).IsNone());
    ASSERT_TRUE(module.SetOwner(cPIN).IsNone());

    // log in
    ASSERT_TRUE(module.GetData("nodestate", value).Is(ErrorEnum::eNotFound));

    // old object is destroyed, but the new one is not relabeled yet
    ASSERT_TRUE(CreateDataObject(mSOFTHSMEnv, "nodestate.new", "paused").IsNone());

    ASSERT_TRUE(module.GetData("nodestate", value).IsNone());
    EXPECT_EQ(value, "paused");

    // the temporary object is adopted
    ASSERT_TRUE(FindDataObjects(mSOFTHSMEnv, handles).IsNone());
    EXPECT_EQ(handles.Size(), 1);

    ASSERT_TRUE(FindDataObjects(mSOFTHSMEnv, "nodestate", handles).IsNone());
    EXPECT_EQ(handles.Size(), 1);

    ASSERT_TRUE(module.GetData("nodestate", value).IsNone());
    EXPECT_EQ(value, "paused");
}

TEST_F(CerthandlerTest, PKCS11DataRemoveRemovesTemporaryObject)
{
    PKCS11Module                         module;
    StaticString<32>                     value;
    StaticArray<pkcs11::ObjectHandle, 4> handles;

    ASSERT_TRUE(
        module.Init(mAllocator, "iam", GetPKCS11ModuleConfig(), mSOFTHSMEnv.GetManager(), *mCryptoProvider).IsNone());
    ASSERT_TRUE(module.SetOwner(cPIN).IsNone());

    ASSERT_TRUE(module.SetData("nodestate", "attached").IsNone());
    ASSERT_TRUE(CreateDataObject(mSOFTHSMEnv, "nodestate.new", "paused").IsNone());

    ASSERT_TRUE(module.RemoveData("nodestate").IsNone());

    EXPECT_TRUE(module.GetData("nodestate", value).Is(ErrorEnum::eNotFound));
    EXPECT_TRUE(FindDataObjects(mSOFTHSMEnv, handles).Is(ErrorEnum::eNotFound));
}

TEST_F(CerthandlerTest, PKCS11DataFailsOnTooLongLabel)
{
    PKCS11Module     module;
    StaticString<32> value;

    ASSERT_TRUE(
        module.Init(mAllocator, "iam", GetPKCS11ModuleConfig(), mSOFTHSMEnv.GetManager(), *mCryptoProvider).IsNone());
    ASSERT_TRUE(module.SetOwner(cPIN).IsNone());

    StaticString<pkcs11::cLabelLen> longLabel;

    ASSERT_TRUE(longLabel.Resize(longLabel.MaxSize()).IsNone());
    std::fill(longLabel.begin(), longLabel.end(), 'a');

    EXPECT_TRUE(module.SetData(longLabel, "attached").Is(ErrorEnum::eNoMemory));
    EXPECT_TRUE(module.GetData(longLabel, value).Is(ErrorEnum::eNoMemory));
    EXPECT_TRUE(module.RemoveData(longLabel).Is(ErrorEnum::eNoMemory));
}

TEST_F(CerthandlerTest, PKCS11DataIsRemovedByClearAndSetOwner)
{
    PKCS11Module                         module;
    StaticString<32>                     value;
    StaticArray<pkcs11::ObjectHandle, 4> handles;

    ASSERT_TRUE(
        module.Init(mAllocator, "iam", GetPKCS11ModuleConfig(), mSOFTHSMEnv.GetManager(), *mCryptoProvider).IsNone());
    ASSERT_TRUE(module.SetOwner(cPIN).IsNone());

    ASSERT_TRUE(module.SetData("nodestate", "attached").IsNone());
    ASSERT_TRUE(module.CreateKey(cPIN, crypto::KeyTypeEnum::eECDSA).mError.IsNone());

    // data object has no CKA_ID, Clear shall not fail on it
    ASSERT_TRUE(module.Clear().IsNone());

    EXPECT_TRUE(module.GetData("nodestate", value).Is(ErrorEnum::eNotFound));
    EXPECT_TRUE(FindAllObjects(mSOFTHSMEnv, handles).Is(ErrorEnum::eNotFound));

    ASSERT_TRUE(module.SetData("nodestate", "attached").IsNone());
    ASSERT_TRUE(module.SetOwner(cPIN).IsNone());

    EXPECT_TRUE(module.GetData("nodestate", value).Is(ErrorEnum::eNotFound));
}

TEST_F(CerthandlerTest, HSMData)
{
    StaticString<32> value;

    RegisterPKCS11Module("iam");

    EXPECT_TRUE(mCertHandler->GetHSMData("iam", "nodestate", value).Is(ErrorEnum::eNotFound));
    EXPECT_TRUE(mCertHandler->SetHSMData("iam", "nodestate", "attached").Is(ErrorEnum::eWrongState));
    EXPECT_TRUE(mCertHandler->RemoveHSMData("iam", "nodestate").IsNone());

    ASSERT_TRUE(mCertHandler->SetOwner("iam", cPIN).IsNone());

    ASSERT_TRUE(mCertHandler->SetHSMData("iam", "nodestate", "attached").IsNone());
    ASSERT_TRUE(mCertHandler->GetHSMData("iam", "nodestate", value).IsNone());
    EXPECT_EQ(value, "attached");

    ASSERT_TRUE(mCertHandler->RemoveHSMData("iam", "nodestate").IsNone());
    EXPECT_TRUE(mCertHandler->GetHSMData("iam", "nodestate", value).Is(ErrorEnum::eNotFound));
}

TEST_F(CerthandlerTest, ApplyCertificate)
{
    RegisterPKCS11Module("iam");
    ASSERT_TRUE(mCertHandler->SetOwner("iam", cPIN).IsNone());

    StaticString<crypto::cCSRPEMLen> csr;
    ASSERT_TRUE(mCertHandler->CreateKey("iam", "Aos Core", cPIN, csr).IsNone());

    // create certificate from CSR, CA priv key, CA cert
    StaticString<crypto::cPrivKeyPEMLen> caKey;
    ASSERT_TRUE(fs::ReadFileToString(CERTIFICATES_DIR "/ca.key", caKey).IsNone());

    StaticString<crypto::cCertPEMLen> caCert;
    ASSERT_TRUE(fs::ReadFileToString(CERTIFICATES_DIR "/ca.pem", caCert).IsNone());

    uint64_t serialNum = 0x333333;
    auto     serial    = Array<uint8_t>(reinterpret_cast<uint8_t*>(&serialNum), sizeof(serialNum));
    StaticString<crypto::cCertPEMLen> clientCertChain;

    ASSERT_TRUE(mCryptoProvider->CreateClientCert(csr, caKey, caCert, serial, clientCertChain).IsNone());

    // add CA cert to the chain
    clientCertChain.Append(caCert);

    // apply client certificate
    CertInfo certInfo;

    // fs::WriteStringToFile(CERTIFICATES_DIR "/client-out.pem", clientCertChain, 0666);
    ASSERT_TRUE(mCertHandler->ApplyCertificate("iam", clientCertChain, certInfo).IsNone());
    EXPECT_EQ(certInfo.mSerial, serial);

    // check storage
    StaticArray<CertInfo, 1> certificates;

    ASSERT_TRUE(mStorage.GetCertsInfo("iam", certificates).IsNone());
    ASSERT_EQ(certificates.Size(), 1);
    ASSERT_EQ(certificates[0], certInfo);
}

TEST_F(CerthandlerTest, CreateSelfSignedCert)
{
    RegisterPKCS11Module("iam");

    ASSERT_TRUE(mCertHandler->SetOwner("iam", cPIN).IsNone());
    ASSERT_TRUE(mCertHandler->CreateSelfSignedCert("iam", cPIN).IsNone());

    StaticArray<CertInfo, 1> certificates;

    ASSERT_TRUE(mStorage.GetCertsInfo("iam", certificates).IsNone());
    ASSERT_EQ(certificates.Size(), 1);
}

TEST_F(CerthandlerTest, GetCertificate)
{
    RegisterPKCS11Module("iam");

    ASSERT_TRUE(mCertHandler->SetOwner("iam", cPIN).IsNone());
    ASSERT_TRUE(mCertHandler->CreateSelfSignedCert("iam", cPIN).IsNone());

    StaticArray<CertInfo, 1> storageCerts;

    ASSERT_TRUE(mStorage.GetCertsInfo("iam", storageCerts).IsNone());
    ASSERT_EQ(storageCerts.Size(), 1);

    CertInfo certInfo;

    ASSERT_TRUE(mCertHandler->GetCertKey("iam", storageCerts[0].mIssuer, storageCerts[0].mSerial, certInfo).IsNone());
    ASSERT_EQ(certInfo, storageCerts[0]);
}

TEST_F(CerthandlerTest, GetCertificateEmptySerial)
{
    RegisterPKCS11Module("iam");

    // create 2 certificates
    ASSERT_TRUE(mCertHandler->SetOwner("iam", cPIN).IsNone());
    ASSERT_TRUE(mCertHandler->CreateSelfSignedCert("iam", cPIN).IsNone());

    sleep(1); // sleep 1 sec to update validity time

    ASSERT_TRUE(mCertHandler->CreateSelfSignedCert("iam", cPIN).IsNone());

    // check storage is updated
    StaticArray<CertInfo, 2> storageCerts;

    ASSERT_TRUE(mStorage.GetCertsInfo("iam", storageCerts).IsNone());
    ASSERT_EQ(storageCerts.Size(), 2);

    // check GetCertificate returns certificate with max mNotAfter
    CertInfo certInfo;

    const auto empty = Array<uint8_t>(nullptr, 0);

    ASSERT_TRUE(mCertHandler->GetCertKey("iam", empty, empty, certInfo).IsNone());
    ASSERT_EQ(certInfo, storageCerts[1]);
}

TEST_F(CerthandlerTest, SubscribeCertChanged)
{
    RegisterPKCS11Module("iam");

    ASSERT_TRUE(mCertHandler->SetOwner("iam", cPIN).IsNone());
    ASSERT_TRUE(mCertHandler->CreateSelfSignedCert("iam", cPIN).IsNone());

    StaticArray<CertInfo, 2> storageCerts;

    ASSERT_TRUE(mStorage.GetCertsInfo("iam", storageCerts).IsNone());
    ASSERT_EQ(storageCerts.Size(), 1);

    iamclient::CertListenerMock certListener;

    EXPECT_CALL(certListener, OnCertKeyChanged(_));
    ASSERT_TRUE(mCertHandler->SubscribeCertKeyListener("iam", certListener).IsNone());
    sleep(1);
    ASSERT_TRUE(mCertHandler->CreateSelfSignedCert("iam", cPIN).IsNone());
    ASSERT_TRUE(mCertHandler->UnsubscribeListener(certListener).IsNone());
}

TEST_F(CerthandlerTest, Clear)
{
    RegisterPKCS11Module("iam");
    ASSERT_TRUE(mCertHandler->SetOwner("iam", cPIN).IsNone());

    // create 2 certificates
    ASSERT_TRUE(mCertHandler->CreateSelfSignedCert("iam", cPIN).IsNone());
    ASSERT_TRUE(mCertHandler->CreateSelfSignedCert("iam", cPIN).IsNone());

    // ensure storage contains certificates
    StaticArray<CertInfo, 2> storageCerts;

    ASSERT_TRUE(mStorage.GetCertsInfo("iam", storageCerts).IsNone());
    ASSERT_EQ(storageCerts.Size(), 2);

    // ensure PKCS11 storage contains two certificates
    StaticArray<pkcs11::ObjectHandle, 3> handles;

    ASSERT_TRUE(FindCertificates(mSOFTHSMEnv, handles).IsNone());
    EXPECT_EQ(handles.Size(), 2);

    // call Clear
    ASSERT_TRUE(mCertHandler->Clear("iam").IsNone());

    // check there is no CertInfo in the storage
    ASSERT_TRUE(mStorage.GetCertsInfo("iam", storageCerts).Is(ErrorEnum::eNotFound));

    // check there is no certificates in PKCS11 storage
    ASSERT_TRUE(FindCertificates(mSOFTHSMEnv, handles).Is(ErrorEnum::eNotFound));
}

TEST_F(CerthandlerTest, TrimCertificates)
{
    RegisterPKCS11Module("iam");
    ASSERT_TRUE(mCertHandler->SetOwner("iam", cPIN).IsNone());

    // create maximum number of certificates
    auto                     maxCertificates = GetCertModuleConfig(crypto::KeyTypeEnum::eRSA).mMaxCertificates;
    StaticArray<CertInfo, 1> oldCertificates;

    ASSERT_TRUE(mCertHandler->CreateSelfSignedCert("iam", cPIN).IsNone());

    ASSERT_TRUE(mStorage.GetCertsInfo("iam", oldCertificates).IsNone());
    ASSERT_EQ(oldCertificates.Size(), 1);

    sleep(1);

    for (size_t i = 1; i < maxCertificates; i++) {
        ASSERT_TRUE(mCertHandler->CreateSelfSignedCert("iam", cPIN).IsNone());
    }

    // create +1
    ASSERT_TRUE(mCertHandler->CreateSelfSignedCert("iam", cPIN).IsNone());

    // ensure storage contains exactly allowed number of certificates
    StaticArray<CertInfo, cCertsPerModule> storageCerts;

    ASSERT_TRUE(mStorage.GetCertsInfo("iam", storageCerts).IsNone());
    ASSERT_EQ(storageCerts.Size(), maxCertificates);
    // and old certificate is removed
    EXPECT_THAT(std::vector<CertInfo>(storageCerts.begin(), storageCerts.end()), Not(Contains(oldCertificates[0])));

    // ensure PKCS11 storage contains exactly allowed number of certificates
    StaticArray<pkcs11::ObjectHandle, cCertsPerModule> handles;

    ASSERT_TRUE(FindCertificates(mSOFTHSMEnv, handles).IsNone());
    EXPECT_EQ(handles.Size(), maxCertificates);
}

TEST_F(CerthandlerTest, ValidateKeysCertificates)
{
    RegisterPKCS11Module("iam");
    ASSERT_TRUE(mCertHandler->SetOwner("iam", cPIN).IsNone());

    // create 2 certificates
    ASSERT_TRUE(mCertHandler->CreateSelfSignedCert("iam", cPIN).IsNone());
    ASSERT_TRUE(mCertHandler->CreateSelfSignedCert("iam", cPIN).IsNone());

    StaticArray<CertInfo, cCertsPerModule> storageCerts;

    ASSERT_TRUE(mStorage.GetCertsInfo("iam", storageCerts).IsNone());
    ASSERT_EQ(storageCerts.Size(), 2);

    // Close CertHandler
    mCertModules.Clear();
    mPKCS11Modules.Clear();
    mCertHandler.Reset();

    // remove one CertInfo from storage
    CertInfo validCert = storageCerts[0];

    CertInfo removedCert = storageCerts[1];
    ASSERT_TRUE(mStorage.RemoveCertInfo("iam", removedCert.mCertURL).IsNone());

    // add bad CertInfo to storage
    CertInfo badCert = removedCert;
    badCert.mCertURL = "broken URL";

    ASSERT_TRUE(mStorage.AddCertInfo("iam", badCert).IsNone());

    // Create CertHandler
    mCertHandler = MakeShared<CertHandler>(&mAllocator, mAllocator);
    ASSERT_TRUE(mCertHandler);
    RegisterPKCS11Module("iam");

    // Check Storage is restored.
    ASSERT_TRUE(mStorage.GetCertsInfo("iam", storageCerts).IsNone());
    ASSERT_EQ(storageCerts.Size(), 2);

    ASSERT_EQ(storageCerts[0], validCert);
    ASSERT_EQ(storageCerts[1], removedCert);
}

TEST_F(CerthandlerTest, RemoveInvalidPKCS11Objects)
{
    // init certhandler & certhandler will init PKCS11 storage
    RegisterPKCS11Module("iam");
    ASSERT_TRUE(mCertHandler->SetOwner("iam", cPIN).IsNone());

    // open session
    Error                             err;
    SharedPtr<pkcs11::SessionContext> session;
    StaticString<pkcs11::cPINLen>     userPIN;

    Tie(userPIN, err) = ReadPIN(GetPKCS11ModuleConfig().mUserPINPath);
    ASSERT_TRUE(err.IsNone());

    Tie(session, err) = mSOFTHSMEnv.OpenUserSession(userPIN, true);
    ASSERT_TRUE(err.IsNone());

    // import invalid cert
    uuid::UUID                                certId;
    StaticString<crypto::cCertPEMLen>         pemCert;
    StaticArray<crypto::x509::Certificate, 1> caCert;

    Tie(certId, err) = uuid::StringToUUID("08080808-0404-0404-0404-121212121212");
    ASSERT_TRUE(err.IsNone());

    ASSERT_TRUE(fs::ReadFileToString(CERTIFICATES_DIR "/ca.pem", pemCert).IsNone());

    ASSERT_TRUE(mCryptoProvider->PEMToX509Certs(pemCert, caCert).IsNone());

    err = pkcs11::Utils(mAllocator, session, *mCryptoProvider).ImportCertificate(certId, "iam", caCert[0]);
    ASSERT_TRUE(err.IsNone());

    // generate invalid key pair
    pkcs11::PrivateKey privKey;
    uuid::UUID         keyId;

    Tie(keyId, err) = uuid::StringToUUID("08080808-0404-0404-0404-000000000000");
    ASSERT_TRUE(err.IsNone());

    Tie(privKey, err)
        = pkcs11::Utils(mAllocator, session, *mCryptoProvider).GenerateRSAKeyPairWithLabel(keyId, "iam", 2048);
    ASSERT_TRUE(err.IsNone());

    // find invalid object handles
    StaticArray<pkcs11::ObjectHandle, 10> handles;

    ASSERT_TRUE(FindAllObjects(mSOFTHSMEnv, handles).IsNone());
    EXPECT_EQ(handles.Size(), 3);

    std::vector<pkcs11::ObjectHandle> badObjects {handles.begin(), handles.end()};

    // close current certificate module
    mCertModules.Clear();
    mPKCS11Modules.Clear();
    mCertHandler.Reset();

    // reinit certhandler to sync certificates/keys with PKCS11 storage
    mCertHandler = MakeShared<CertHandler>(&mAllocator, mAllocator);
    ASSERT_TRUE(mCertHandler);
    RegisterPKCS11Module("iam");

    // create key, because certmodule updates PKCS11 storage after that only
    StaticString<crypto::cCSRPEMLen> csr;

    ASSERT_TRUE(mCertHandler->CreateKey("iam", "Aos Core", cPIN, csr).IsNone());

    // check invalid certificate is removed
    ASSERT_TRUE(FindAllObjects(mSOFTHSMEnv, handles).IsNone());

    EXPECT_THAT(
        std::vector<pkcs11::ObjectHandle>(handles.begin(), handles.end()), Not(Contains(AnyOfArray(badObjects))));
}

TEST_F(CerthandlerTest, RenewCertificate)
{
    RegisterPKCS11Module("iam");
    ASSERT_TRUE(mCertHandler->SetOwner("iam", cPIN).IsNone());

    ApplyCertificate(*mCertHandler, *mCryptoProvider, "iam", cPIN);

    RegisterPKCS11Module("sm");
    ApplyCertificate(*mCertHandler, *mCryptoProvider, "sm", cPIN);

    mCertModules.Clear();
    mPKCS11Modules.Clear();
    mCertHandler.Reset();

    // check certificate number
    StaticArray<pkcs11::ObjectHandle, pkcs11::cKeysPerToken> handles;

    ASSERT_TRUE(FindCertificates(mSOFTHSMEnv, handles).IsNone());
    ASSERT_EQ(handles.Size(), 3); // 1 root certificate + 2 generated

    // reinit certhandler to sync certificates/keys with PKCS11 storage
    mCertHandler = MakeShared<CertHandler>(&mAllocator, mAllocator);
    ASSERT_TRUE(mCertHandler);
    RegisterPKCS11Module("iam");
    RegisterPKCS11Module("sm");

    // create key, because certmodule updates PKCS11 storage afterwards only
    StaticString<crypto::cCSRPEMLen> csr;

    ASSERT_TRUE(mCertHandler->CreateKey("iam", "Aos Core", cPIN, csr).IsNone());

    // check certificate number is not changed
    ASSERT_TRUE(FindCertificates(mSOFTHSMEnv, handles).IsNone());
    ASSERT_EQ(handles.Size(), 3); // 1 root certificate + 2 generated
}

TEST_F(CerthandlerTest, UpdateRootCertsAndGetRootCerts)
{
    StaticString<crypto::cCertPEMLen>                 caCert;
    StaticArray<StaticString<crypto::cCertPEMLen>, 1> pemCerts;
    StaticArray<CertInfo, cCertsPerModule>            infos;
    StaticArray<CertInfo, cCertsPerModule>            allCerts;

    RegisterPKCS11Module("rootcerts", crypto::KeyTypeEnum::eRSA, CertModuleTypeEnum::eRootCerts);
    ASSERT_TRUE(mCertHandler->SetOwner("rootcerts", cPIN).IsNone());

    ASSERT_TRUE(fs::ReadFileToString(CERTIFICATES_DIR "/ca.pem", caCert).IsNone());
    ASSERT_TRUE(pemCerts.PushBack(caCert).IsNone());

    ASSERT_TRUE(mCertHandler->UpdateRootCerts(pemCerts, infos).IsNone());
    ASSERT_FALSE(infos.IsEmpty());

    ASSERT_TRUE(mCertHandler->GetRootCerts(allCerts).IsNone());
    EXPECT_EQ(allCerts, infos);

    mCertModules.Clear();
    mPKCS11Modules.Clear();
    mCertHandler.Reset();
    allCerts.Clear();

    mCertHandler = MakeShared<CertHandler>(&mAllocator, mAllocator);

    RegisterPKCS11Module("rootcerts", crypto::KeyTypeEnum::eRSA, CertModuleTypeEnum::eRootCerts);

    ASSERT_TRUE(mCertHandler->GetRootCerts(allCerts).IsNone());
    EXPECT_EQ(allCerts, infos);
}

TEST_F(CerthandlerTest, GetRootCertsNoRootCertsModule)
{
    StaticArray<CertInfo, cCertsPerModule> allCerts;

    RegisterPKCS11Module("iam");

    ASSERT_TRUE(mCertHandler->GetRootCerts(allCerts).Is(ErrorEnum::eNotFound));
}

TEST_F(CerthandlerTest, UpdateRootCertsNoRootCertsModule)
{
    StaticArray<StaticString<crypto::cCertPEMLen>, 1> pemCerts;
    StaticArray<CertInfo, cCertsPerModule>            infos;

    RegisterPKCS11Module("iam");

    ASSERT_TRUE(pemCerts.EmplaceBack("pem").IsNone());

    ASSERT_TRUE(mCertHandler->UpdateRootCerts(pemCerts, infos).Is(ErrorEnum::eNotFound));
}

TEST_F(CerthandlerTest, UpdateRootCertsRejectsEmptySet)
{
    StaticArray<StaticString<crypto::cCertPEMLen>, 1> pemCerts;
    StaticArray<CertInfo, cCertsPerModule>            infos;

    RegisterPKCS11Module("rootcerts", crypto::KeyTypeEnum::eRSA, CertModuleTypeEnum::eRootCerts);
    ASSERT_TRUE(mCertHandler->SetOwner("rootcerts", cPIN).IsNone());

    ASSERT_TRUE(mCertHandler->UpdateRootCerts(pemCerts, infos).Is(ErrorEnum::eInvalidArgument));
}

TEST_F(CerthandlerTest, UnknownStorageID)
{
    constexpr auto cUnknown = "unknown";

    StaticString<crypto::cCSRPEMLen> csr;
    CertInfo                         info;
    iamclient::CertListenerMock      certListener;

    EXPECT_TRUE(mCertHandler->SetOwner(cUnknown, cPIN).Is(ErrorEnum::eNotFound));
    EXPECT_TRUE(mCertHandler->Clear(cUnknown).Is(ErrorEnum::eNotFound));
    EXPECT_TRUE(mCertHandler->CreateKey(cUnknown, "Aos Core", cPIN, csr).Is(ErrorEnum::eNotFound));
    EXPECT_TRUE(mCertHandler->ApplyCertificate(cUnknown, "pem", info).Is(ErrorEnum::eNotFound));
    EXPECT_TRUE(mCertHandler->GetCertKey(cUnknown, Array<uint8_t>(), Array<uint8_t>(), info).Is(ErrorEnum::eNotFound));
    EXPECT_TRUE(mCertHandler->SubscribeCertKeyListener(cUnknown, certListener).Is(ErrorEnum::eNotFound));
    EXPECT_TRUE(mCertHandler->SubscribeRootCertsListener(certListener).Is(ErrorEnum::eNotFound));
    EXPECT_TRUE(mCertHandler->UnsubscribeListener(certListener).Is(ErrorEnum::eNotFound));
    EXPECT_TRUE(mCertHandler->CreateSelfSignedCert(cUnknown, cPIN).Is(ErrorEnum::eNotFound));
    EXPECT_TRUE(mCertHandler->GetModuleConfig(cUnknown).mError.Is(ErrorEnum::eNotFound));

    StaticString<32> value;

    EXPECT_TRUE(mCertHandler->GetHSMData(cUnknown, "nodestate", value).Is(ErrorEnum::eNotFound));
    EXPECT_TRUE(mCertHandler->SetHSMData(cUnknown, "nodestate", "attached").Is(ErrorEnum::eNotFound));
    EXPECT_TRUE(mCertHandler->RemoveHSMData(cUnknown, "nodestate").Is(ErrorEnum::eNotFound));
}

TEST_F(CerthandlerTest, GetStorageIDsNoMemory)
{
    StaticArray<StaticString<cStorageIDLen>, 1> storageIDs;

    RegisterPKCS11Module("iam");
    RegisterPKCS11Module("sm");

    EXPECT_TRUE(mCertHandler->GetStorageIDs(storageIDs).Is(ErrorEnum::eNoMemory));
}

TEST_F(CerthandlerTest, ModuleOperationsFailWhenNotOwned)
{
    StaticString<crypto::cCSRPEMLen> csr;
    CertInfo                         info;
    iamclient::CertListenerMock      certListener;

    RegisterPKCS11Module("iam");

    EXPECT_FALSE(mCertHandler->CreateKey("iam", "Aos Core", cPIN, csr).IsNone());
    EXPECT_FALSE(mCertHandler->CreateSelfSignedCert("iam", cPIN).IsNone());

    EXPECT_FALSE(mCertHandler->ApplyCertificate("iam", "not a pem certificate", info).IsNone());

    EXPECT_TRUE(mCertHandler->SubscribeCertKeyListener("iam", certListener).Is(ErrorEnum::eNotFound));
    EXPECT_FALSE(
        mCertHandler->GetCertKey("iam", String("issuer").AsByteArray(), String("serial").AsByteArray(), info).IsNone());

    StaticArray<uint8_t, crypto::cSerialNumSize + 1> longSerial;

    ASSERT_TRUE(longSerial.Resize(crypto::cSerialNumSize + 1, 0x01).IsNone());
    EXPECT_FALSE(mCertHandler->GetCertKey("iam", Array<uint8_t>(), longSerial, info).IsNone());
}

TEST_F(CerthandlerTest, CreateKeyFailsOnLongSubject)
{
    StaticString<crypto::cCSRPEMLen> csr;

    RegisterPKCS11Module("iam");
    ASSERT_TRUE(mCertHandler->SetOwner("iam", cPIN).IsNone());

    const std::string longSubject(4096, 'a');

    EXPECT_FALSE(mCertHandler->CreateKey("iam", longSubject.c_str(), cPIN, csr).IsNone());
}

TEST_F(CerthandlerTest, SetOwnerAndClearModuleErrors)
{
    PKCS11Module module;
    CertModule   certModule;
    auto         config = GetPKCS11ModuleConfig();

    config.mUserPINPath = "/not/existing/dir/pin.txt";

    ASSERT_TRUE(module.Init(mAllocator, "bad-pin", config, mSOFTHSMEnv.GetManager(), *mCryptoProvider).IsNone());
    ASSERT_TRUE(certModule
                    .Init(mAllocator, "bad-pin", GetCertModuleConfig(crypto::KeyTypeEnum::eRSA), *mCryptoProvider,
                        module, mStorage)
                    .IsNone());
    ASSERT_TRUE(mCertHandler->RegisterModule(certModule).IsNone());

    EXPECT_FALSE(mCertHandler->SetOwner("bad-pin", cPIN).IsNone());

    // own token with a regular module and corrupt PIN file: clear fails on login
    RegisterPKCS11Module("iam");
    ASSERT_TRUE(mCertHandler->SetOwner("iam", cPIN).IsNone());

    ASSERT_TRUE(fs::WriteStringToFile(GetPKCS11ModuleConfig().mUserPINPath, "wrong-pin", 0600).IsNone());

    PKCS11Module wrongPINModule;
    CertModule   wrongPINCertModule;

    ASSERT_TRUE(wrongPINModule
                    .Init(mAllocator, "wrong-pin", GetPKCS11ModuleConfig(), mSOFTHSMEnv.GetManager(), *mCryptoProvider)
                    .IsNone());
    auto certModuleConfig = GetCertModuleConfig(crypto::KeyTypeEnum::eRSA);

    // validation would fail on login
    certModuleConfig.mSkipValidation = true;

    ASSERT_TRUE(
        wrongPINCertModule.Init(mAllocator, "wrong-pin", certModuleConfig, *mCryptoProvider, wrongPINModule, mStorage)
            .IsNone());
    ASSERT_TRUE(mCertHandler->RegisterModule(wrongPINCertModule).IsNone());

    EXPECT_FALSE(mCertHandler->Clear("wrong-pin").IsNone());

    StaticArray<StaticString<cURLLen>, cCertsPerModule> invalidCerts, invalidKeys;
    StaticArray<CertInfo, cCertsPerModule>              validCerts;

    EXPECT_FALSE(wrongPINModule.ValidateKeysCertificates(invalidCerts, invalidKeys, validCerts).IsNone());
}

TEST_F(CerthandlerTest, CertChangeNotifiesOnlyMatchingSubscription)
{
    RegisterPKCS11Module("iam");
    ASSERT_TRUE(mCertHandler->SetOwner("iam", cPIN).IsNone());
    RegisterPKCS11Module("sm");

    ASSERT_TRUE(mCertHandler->CreateSelfSignedCert("iam", cPIN).IsNone());

    iamclient::CertListenerMock certListener;

    EXPECT_CALL(certListener, OnCertKeyChanged(_)).Times(0);

    ASSERT_TRUE(mCertHandler->SubscribeCertKeyListener("iam", certListener).IsNone());
    ASSERT_TRUE(mCertHandler->CreateSelfSignedCert("sm", cPIN).IsNone());
    ASSERT_TRUE(mCertHandler->UnsubscribeListener(certListener).IsNone());
}

TEST_F(CerthandlerTest, PKCS11TeeLoginTypes)
{
    auto config = GetPKCS11ModuleConfig();

    config.mUserPINPath.Clear();

    {
        EnvGuard     env("CKTEEC_LOGIN_TYPE", "unknown");
        PKCS11Module module;

        ASSERT_TRUE(module.Init(mAllocator, "tee", config, mSOFTHSMEnv.GetManager(), *mCryptoProvider).IsNone());
        EXPECT_TRUE(module.SetOwner(cPIN).Is(ErrorEnum::eInvalidArgument));
    }

    // SoftHSM doesn't support TEE login: token init without SO PIN fails
    for (const auto loginType : {"public", "user", "group"}) {
        EnvGuard     env("CKTEEC_LOGIN_TYPE", loginType);
        PKCS11Module module;

        ASSERT_TRUE(module.Init(mAllocator, "tee", config, mSOFTHSMEnv.GetManager(), *mCryptoProvider).IsNone());
        EXPECT_FALSE(module.SetOwner(cPIN).IsNone()) << loginType;
    }
}

TEST_F(CerthandlerTest, PKCS11TeeLoginOnOwnedToken)
{
    PKCS11Module owner;

    ASSERT_TRUE(
        owner.Init(mAllocator, "owner", GetPKCS11ModuleConfig(), mSOFTHSMEnv.GetManager(), *mCryptoProvider).IsNone());
    ASSERT_TRUE(owner.SetOwner(cPIN).IsNone());

    auto config = GetPKCS11ModuleConfig();

    config.mUserPINPath.Clear();

    EnvGuard     env("CKTEEC_LOGIN_TYPE", "public");
    PKCS11Module module;

    // user PIN is not read from file for TEE login
    ASSERT_TRUE(module.Init(mAllocator, "tee", config, mSOFTHSMEnv.GetManager(), *mCryptoProvider).IsNone());
}

TEST_F(CerthandlerTest, PKCS11InitErrors)
{
    PKCS11Module owner;

    ASSERT_TRUE(
        owner.Init(mAllocator, "owner", GetPKCS11ModuleConfig(), mSOFTHSMEnv.GetManager(), *mCryptoProvider).IsNone());
    ASSERT_TRUE(owner.SetOwner(cPIN).IsNone());

    {
        PKCS11Module module;
        auto         config = GetPKCS11ModuleConfig();

        config.mUserPINPath = "/not/existing/dir/pin.txt";

        EXPECT_FALSE(module.Init(mAllocator, "no-pin", config, mSOFTHSMEnv.GetManager(), *mCryptoProvider).IsNone());
    }

    {
        PKCS11Module module;
        auto         config = GetPKCS11ModuleConfig();

        config.mSlotID.SetValue(0xFFFF);

        EXPECT_FALSE(module.Init(mAllocator, "bad-slot", config, mSOFTHSMEnv.GetManager(), *mCryptoProvider).IsNone());
    }
}

TEST_F(CerthandlerTest, PKCS11OperationsFailWhenNotOwned)
{
    PKCS11Module                              module;
    StaticString<crypto::cCertPEMLen>         caCertPem;
    StaticArray<crypto::x509::Certificate, 1> certs;
    CertInfo                                  info;
    StaticString<pkcs11::cPINLen>             password;

    ASSERT_TRUE(module.Init(mAllocator, "unowned", GetPKCS11ModuleConfig(), mSOFTHSMEnv.GetManager(), *mCryptoProvider)
                    .IsNone());

    ASSERT_TRUE(fs::ReadFileToString(CERTIFICATES_DIR "/ca.pem", caCertPem).IsNone());
    ASSERT_TRUE(mCryptoProvider->PEMToX509Certs(caCertPem, certs).IsNone());

    EXPECT_FALSE(module.CreateKey(cPIN, crypto::KeyTypeEnum::eRSA).mError.IsNone());
    EXPECT_FALSE(module.ApplyCert(certs, info, password).IsNone());
    EXPECT_FALSE(module.RemoveCert("pkcs11:token=aos;object=unowned;id=%01", "").IsNone());
    EXPECT_FALSE(module.RemoveKey("pkcs11:token=aos;object=unowned;id=%01", "").IsNone());
}

TEST_F(CerthandlerTest, PKCS11CreateKeyFailsToDeleteEvictedKey)
{
    PKCS11Module module;

    ASSERT_TRUE(
        module.Init(mAllocator, "evict", GetPKCS11ModuleConfig(), mSOFTHSMEnv.GetManager(), *mCryptoProvider).IsNone());
    ASSERT_TRUE(module.SetOwner(cPIN).IsNone());

    auto staleKey = module.CreateKey(cPIN, crypto::KeyTypeEnum::eECDSA);
    ASSERT_TRUE(staleKey.mError.IsNone());

    // clear removes token objects but keeps pending keys
    ASSERT_TRUE(module.Clear().IsNone());

    // evicting the stale pending key fails, but key creation continues
    for (size_t i = 0; i < cCertsPerModule; ++i) {
        auto key = module.CreateKey(cPIN, crypto::KeyTypeEnum::eECDSA);
        EXPECT_TRUE(key.mError.IsNone()) << i;
    }
}

TEST_F(CerthandlerTest, PKCS11ApplyCertFailsOnNonCAIssuer)
{
    RegisterPKCS11Module("iam");
    ASSERT_TRUE(mCertHandler->SetOwner("iam", cPIN).IsNone());

    StaticString<crypto::cCSRPEMLen> csr;
    ASSERT_TRUE(mCertHandler->CreateKey("iam", "Aos Core", cPIN, csr).IsNone());

    StaticString<crypto::cPrivKeyPEMLen> caKey;
    ASSERT_TRUE(fs::ReadFileToString(CERTIFICATES_DIR "/ca.key", caKey).IsNone());

    StaticString<crypto::cCertPEMLen> caCert;
    ASSERT_TRUE(fs::ReadFileToString(CERTIFICATES_DIR "/ca.pem", caCert).IsNone());

    uint64_t serialNum = 0x444444;
    auto     serial    = Array<uint8_t>(reinterpret_cast<uint8_t*>(&serialNum), sizeof(serialNum));
    StaticString<crypto::cCertPEMLen> clientCert;

    ASSERT_TRUE(mCryptoProvider->CreateClientCert(csr, caKey, caCert, serial, clientCert).IsNone());

    StaticArray<crypto::x509::Certificate, 2> chain;

    ASSERT_TRUE(mCryptoProvider->PEMToX509Certs(clientCert, chain).IsNone());
    ASSERT_EQ(chain.Size(), 1);

    ASSERT_TRUE(chain.PushBack(chain[0]).IsNone());

    CertInfo                      info;
    StaticString<pkcs11::cPINLen> password;

    EXPECT_FALSE(mPKCS11Modules[0].ApplyCert(chain, info, password).IsNone());
}

TEST_F(CerthandlerTest, PKCS11ValidateInvalidCertificateObject)
{
    constexpr auto cStorageID = "bad-cert";

    PKCS11Module module;

    ASSERT_TRUE(module.Init(mAllocator, cStorageID, GetPKCS11ModuleConfig(), mSOFTHSMEnv.GetManager(), *mCryptoProvider)
                    .IsNone());
    ASSERT_TRUE(module.SetOwner(cPIN).IsNone());

    Error                             err;
    SharedPtr<pkcs11::SessionContext> session;
    StaticString<pkcs11::cPINLen>     userPIN;

    Tie(userPIN, err) = ReadPIN(GetPKCS11ModuleConfig().mUserPINPath);
    ASSERT_TRUE(err.IsNone());

    Tie(session, err) = mSOFTHSMEnv.OpenUserSession(userPIN, true);
    ASSERT_TRUE(err.IsNone());

    uuid::UUID id;

    Tie(id, err) = uuid::StringToUUID("08080808-0404-0404-0404-121212121212");
    ASSERT_TRUE(err.IsNone());

    CK_OBJECT_CLASS     certClass = CKO_CERTIFICATE;
    CK_CERTIFICATE_TYPE certType  = CKC_X_509;
    CK_BBOOL            trueVal   = CK_TRUE;
    uint8_t             subject[] = {0x30, 0x00};
    uint8_t             value[]   = {0x01, 0x02, 0x03};
    StaticString<16>    label {cStorageID};

    StaticArray<pkcs11::ObjectAttribute, pkcs11::cObjectAttributesCount> templ;

    ASSERT_TRUE(templ.EmplaceBack(CKA_CLASS, Array<uint8_t>(reinterpret_cast<uint8_t*>(&certClass), sizeof(certClass)))
                    .IsNone());
    ASSERT_TRUE(
        templ.EmplaceBack(CKA_CERTIFICATE_TYPE, Array<uint8_t>(reinterpret_cast<uint8_t*>(&certType), sizeof(certType)))
            .IsNone());
    ASSERT_TRUE(templ.EmplaceBack(CKA_TOKEN, Array<uint8_t>(&trueVal, sizeof(trueVal))).IsNone());
    ASSERT_TRUE(templ.EmplaceBack(CKA_SUBJECT, Array<uint8_t>(subject, sizeof(subject))).IsNone());
    ASSERT_TRUE(templ.EmplaceBack(CKA_VALUE, Array<uint8_t>(value, sizeof(value))).IsNone());
    ASSERT_TRUE(templ.EmplaceBack(CKA_ID, Array<uint8_t>(id.begin(), id.Size())).IsNone());
    ASSERT_TRUE(templ.EmplaceBack(CKA_LABEL, label.AsByteArray()).IsNone());

    ASSERT_TRUE(session->CreateObject(templ).mError.IsNone());

    StaticArray<CertInfo, cCertsPerModule> validCerts;

    EXPECT_FALSE(module.ValidateRootCertificates(validCerts).IsNone());

    // key pair with the same id: certificate is used to create valid info
    pkcs11::PrivateKey privKey;

    Tie(privKey, err) = pkcs11::Utils(mAllocator, session, *mCryptoProvider)
                            .GenerateECDSAKeyPairWithLabel(id, cStorageID, pkcs11::EllipticCurve::eP384);
    ASSERT_TRUE(err.IsNone());

    StaticArray<StaticString<cURLLen>, cCertsPerModule> invalidCerts, invalidKeys;

    EXPECT_FALSE(module.ValidateKeysCertificates(invalidCerts, invalidKeys, validCerts).IsNone());
}

TEST_F(CerthandlerTest, PKCS11ValidateTooManyCertificates)
{
    PKCS11Module                              module;
    StaticString<crypto::cCertPEMLen>         caCertPem;
    StaticArray<crypto::x509::Certificate, 1> certs;

    ASSERT_TRUE(
        module.Init(mAllocator, "many-certs", GetPKCS11ModuleConfig(), mSOFTHSMEnv.GetManager(), *mCryptoProvider)
            .IsNone());
    ASSERT_TRUE(module.SetOwner(cPIN).IsNone());

    ASSERT_TRUE(fs::ReadFileToString(CERTIFICATES_DIR "/ca.pem", caCertPem).IsNone());
    ASSERT_TRUE(mCryptoProvider->PEMToX509Certs(caCertPem, certs).IsNone());

    for (size_t i = 0; i < cCertsPerModule + 1; ++i) {
        CertInfo info;

        ASSERT_TRUE(module.AddCert(certs[0], "", info).IsNone());
    }

    StaticArray<CertInfo, cCertsPerModule>              validCerts;
    StaticArray<StaticString<cURLLen>, cCertsPerModule> invalidCerts, invalidKeys;

    EXPECT_TRUE(module.ValidateRootCertificates(validCerts).Is(ErrorEnum::eNoMemory));
    EXPECT_TRUE(module.ValidateKeysCertificates(invalidCerts, invalidKeys, validCerts).Is(ErrorEnum::eNoMemory));
}

TEST_F(CerthandlerTest, PKCS11ValidateKeysCertificatesResultFull)
{
    RegisterPKCS11Module("iam");
    ASSERT_TRUE(mCertHandler->SetOwner("iam", cPIN).IsNone());

    ApplyCertificate(*mCertHandler, *mCryptoProvider, "iam", cPIN);

    StaticArray<StaticString<cURLLen>, cCertsPerModule> invalidCerts, invalidKeys;
    StaticArray<CertInfo, 1>                            validCerts;

    ASSERT_TRUE(validCerts.EmplaceBack().IsNone());

    EXPECT_TRUE(
        mPKCS11Modules[0].ValidateKeysCertificates(invalidCerts, invalidKeys, validCerts).Is(ErrorEnum::eNoMemory));
}

TEST_F(CerthandlerTest, PKCS11ValidateKeysCertificatesFailsWithoutMemory)
{
    TestAllocator alloc;
    PKCS11Module  module;
    CertModule    certModule;
    bool          hitOOM = false;

    ASSERT_TRUE(
        module.Init(alloc, "keys-oom", GetPKCS11ModuleConfig(), mSOFTHSMEnv.GetManager(), *mCryptoProvider).IsNone());
    ASSERT_TRUE(certModule
                    .Init(mAllocator, "keys-oom", GetCertModuleConfig(crypto::KeyTypeEnum::eRSA), *mCryptoProvider,
                        module, mStorage)
                    .IsNone());
    ASSERT_TRUE(mCertHandler->RegisterModule(certModule).IsNone());
    ASSERT_TRUE(mCertHandler->SetOwner("keys-oom", cPIN).IsNone());

    ApplyCertificate(*mCertHandler, *mCryptoProvider, "keys-oom", cPIN);

    for (size_t n = 0; n <= 8; ++n) {
        StaticArray<StaticString<cURLLen>, cCertsPerModule> invalidCerts, invalidKeys;
        StaticArray<CertInfo, cCertsPerModule>              validCerts;

        alloc.FailAt(n, TestAllocator::cUnlimited);

        auto err = module.ValidateKeysCertificates(invalidCerts, invalidKeys, validCerts);

        alloc.Reset();

        if (err.IsNone()) {
            break;
        }

        EXPECT_TRUE(err.Is(ErrorEnum::eNoMemory)) << n;

        hitOOM = true;
    }

    EXPECT_TRUE(hitOOM);
}

} // namespace aos::iam::certhandler
