/*
 * Copyright (C) 2025 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <openssl/asn1.h>
#include <openssl/asn1t.h>
#include <openssl/bio.h>
#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/objects.h>
#include <openssl/ossl_typ.h>
#include <openssl/param_build.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <core/common/tools/logger.hpp>

#include "cryptoprovider.hpp"
#include "seqoid.hpp"

namespace aos::crypto {

/***********************************************************************************************************************
 * Statics
 **********************************************************************************************************************/

namespace {

constexpr auto cOSSLMaxNameSize    = 50; // taken from openssl sources: include/internal/sizes.h
constexpr auto cRNGStrength        = 256;
constexpr auto cASN1GetObjectError = 0x80;

Error AddDNSNames(const Array<StaticString<cDNSNameLen>>& dnsNames, STACK_OF(X509_EXTENSION) & extensions)
{
    if (dnsNames.IsEmpty()) {
        return ErrorEnum::eNone;
    }

    auto generalNames = DeferRelease(
        GENERAL_NAMES_new(), [](GENERAL_NAMES* names) { sk_GENERAL_NAME_pop_free(names, GENERAL_NAME_free); });

    if (!generalNames) {
        return OPENSSL_ERROR();
    }

    for (const auto& dns : dnsNames) {
        auto generalName = a2i_GENERAL_NAME(nullptr, nullptr, nullptr, GEN_DNS, dns.CStr(), 0);
        if (generalName == nullptr) {
            return OPENSSL_ERROR();
        }

        if (sk_GENERAL_NAME_push(generalNames.Get(), generalName) == 0) {
            GENERAL_NAME_free(generalName);

            return OPENSSL_ERROR();
        }
    }

    auto gnExt = X509V3_EXT_i2d(NID_subject_alt_name, 0, generalNames.Get());
    if (!gnExt) {
        return OPENSSL_ERROR();
    }

    if (sk_X509_EXTENSION_push(&extensions, gnExt) == 0) {
        return OPENSSL_ERROR();
    }

    return ErrorEnum::eNone;
}

Error AddExtraExtensions(const Array<asn1::Extension>& extra, STACK_OF(X509_EXTENSION) & extensions)
{
    for (const auto& ext : extra) {
        auto nid = OBJ_txt2nid(ext.mID.CStr());
        if (nid == NID_undef) {
            return AOS_ERROR_WRAP(Error(ErrorEnum::eInvalidArgument, "bad OID"));
        }

        if (nid != NID_ext_key_usage) {
            return AOS_ERROR_WRAP(Error(ErrorEnum::eNotSupported, "not supported extension"));
        }

        // Decode the ASN.1 sequence into STACK_OF(ASN1_OBJECT)
        const uint8_t* p        = ext.mValue.Get();
        auto*          rawValue = ASN1_item_d2i(nullptr, &p, ext.mValue.Size(), ASN1_ITEM_rptr(SEQ_OID));
        auto           eku      = DeferRelease(reinterpret_cast<SEQ_OID*>(rawValue), // NOSONAR cpp:S3630
                           [](SEQ_OID* oids) { return sk_ASN1_OBJECT_pop_free(oids, ASN1_OBJECT_free); });

        if (!eku) {
            return OPENSSL_ERROR();
        }

        // Create the X509 extension for EKU and push
        X509_EXTENSION* x509ext = X509V3_EXT_i2d(NID_ext_key_usage, 0, eku.Get());
        if (!x509ext) {
            return OPENSSL_ERROR();
        }

        if (sk_X509_EXTENSION_push(&extensions, x509ext) == 0) {
            X509_EXTENSION_free(x509ext);
            return OPENSSL_ERROR();
        }
    }

    return ErrorEnum::eNone;
}

Error ConvertX509NameToDer(const X509_NAME* src, Array<uint8_t>& dst)
{
    if (!src) {
        return AOS_ERROR_WRAP(ErrorEnum::eInvalidArgument);
    }

    int32_t derSize = i2d_X509_NAME(src, nullptr);
    if (derSize <= 0) {
        return AOS_ERROR_WRAP(ErrorEnum::eFailed);
    }

    if (auto err = dst.Resize(derSize); !err.IsNone()) {
        return AOS_ERROR_WRAP(ErrorEnum::eFailed);
    }

    if (auto dstBuf = dst.Get(); i2d_X509_NAME(src, &dstBuf) <= 0) {
        return AOS_ERROR_WRAP(ErrorEnum::eFailed);
    }

    return ErrorEnum::eNone;
}

Error ConvertASN1IntToBN(const ASN1_INTEGER* src, Array<uint8_t>& dst)
{
    if (!src) {
        return AOS_ERROR_WRAP(ErrorEnum::eInvalidArgument);
    }

    auto bn = DeferRelease(ASN1_INTEGER_to_BN(src, nullptr), BN_free);
    if (!bn) {
        return AOS_ERROR_WRAP(ErrorEnum::eFailed);
    }

    int32_t size = BN_num_bytes(bn.Get());

    if (auto err = dst.Resize(size); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (BN_bn2bin(bn.Get(), dst.Get()) <= 0) {
        return AOS_ERROR_WRAP(ErrorEnum::eFailed);
    }

    return ErrorEnum::eNone;
}

Error GetSubjectKeyID(const X509* cert, Array<uint8_t>& skid)
{
    auto ext = X509_get_ext_d2i(cert, NID_subject_key_identifier, nullptr, nullptr);

    auto rawSkid = DeferRelease(static_cast<ASN1_OCTET_STRING*>(ext), ASN1_OCTET_STRING_free);
    if (!rawSkid) {
        return ErrorEnum::eNone;
    }

    skid.Clear();

    auto data = ASN1_STRING_get0_data(rawSkid.Get());
    auto len  = ASN1_STRING_length(rawSkid.Get());

    if (auto err = skid.Insert(skid.begin(), data, data + len); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error GetAuthorityKeyID(const X509* cert, Array<uint8_t>& akid)
{
    auto ext = X509_get_ext_d2i(cert, NID_authority_key_identifier, nullptr, nullptr);

    auto rawAkid = DeferRelease(static_cast<AUTHORITY_KEYID*>(ext), AUTHORITY_KEYID_free);
    if (!rawAkid) {
        return ErrorEnum::eNone;
    }

    if (!rawAkid.Get() || !rawAkid.Get()->keyid) {
        return OPENSSL_ERROR();
    }

    akid.Clear();

    auto data = ASN1_STRING_get0_data(rawAkid.Get()->keyid);
    auto len  = ASN1_STRING_length(rawAkid.Get()->keyid);

    if (auto err = akid.Insert(akid.begin(), data, data + len); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error GetBasicConstraints(const X509* cert, bool& isCA)
{
    isCA = false;

    auto ext = X509_get_ext_d2i(cert, NID_basic_constraints, nullptr, nullptr);
    auto bc  = DeferRelease(static_cast<BASIC_CONSTRAINTS*>(ext), BASIC_CONSTRAINTS_free);
    if (!bc) {
        return ErrorEnum::eNone;
    }

    isCA = bc.Get()->ca != 0;

    return ErrorEnum::eNone;
}

Error GetKeyUsage(X509* cert, Optional<uint32_t>& keyUsage)
{
    keyUsage.Reset();

    if (X509_get_ext_by_NID(cert, NID_key_usage, -1) < 0) {
        return ErrorEnum::eNone;
    }

    keyUsage.SetValue(X509_get_key_usage(cert));

    return ErrorEnum::eNone;
}

Error GetAltNameURIs(const X509* cert, int32_t nid, Array<StaticString<cURLLen>>& uris)
{
    auto ext   = X509_get_ext_d2i(cert, nid, nullptr, nullptr);
    auto names = DeferRelease(static_cast<GENERAL_NAMES*>(ext),
        [](GENERAL_NAMES* names) { sk_GENERAL_NAME_pop_free(names, GENERAL_NAME_free); });
    if (!names) {
        return ErrorEnum::eNone;
    }

    uris.Clear();

    const int32_t count = sk_GENERAL_NAME_num(names.Get());
    for (int32_t i = 0; i < count; ++i) {
        const GENERAL_NAME* name = sk_GENERAL_NAME_value(names.Get(), i);
        if (!name || name->type != GEN_URI || !name->d.uniformResourceIdentifier) {
            continue;
        }

        const ASN1_IA5STRING* uri  = name->d.uniformResourceIdentifier;
        const auto*           data = reinterpret_cast<const char*>(ASN1_STRING_get0_data(uri));
        const int32_t         len  = ASN1_STRING_length(uri);

        if (len <= 0 || !data) {
            continue;
        }

        StaticString<cURLLen> str;

        if (auto err = str.Insert(str.begin(), data, data + len); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }

        if (auto err = uris.PushBack(str); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    }

    return ErrorEnum::eNone;
}

Error GetIssuerAltNameURIs(const X509* cert, Array<StaticString<cURLLen>>& uris)
{
    return GetAltNameURIs(cert, NID_issuer_alt_name, uris);
}

Error GetSubjectAltNameURIs(const X509* cert, Array<StaticString<cURLLen>>& uris)
{
    return GetAltNameURIs(cert, NID_subject_alt_name, uris);
}

Error ConvertASN1Time(const ASN1_TIME* src, Time& dst)
{
    if (!src) {
        return AOS_ERROR_WRAP(ErrorEnum::eInvalidArgument);
    }

    tm tmp = {};

    if (ASN1_TIME_to_tm(src, &tmp) != 1) {
        return OPENSSL_ERROR();
    }

    auto seconds = timegm(&tmp);
    if (seconds < 0) {
        return AOS_ERROR_WRAP(errno);
    }

    dst = Time::Unix(seconds, 0);

    return ErrorEnum::eNone;
}

Error SetRSAPubKey(const EVP_PKEY* src, Variant<ECDSAPublicKey, RSAPublicKey>& dst)
{
    BIGNUM* n = nullptr;
    BIGNUM* e = nullptr;

    if (EVP_PKEY_get_bn_param(src, OSSL_PKEY_PARAM_RSA_N, &n) <= 0) {
        return OPENSSL_ERROR();
    }

    if (EVP_PKEY_get_bn_param(src, OSSL_PKEY_PARAM_RSA_E, &e) <= 0) {
        return OPENSSL_ERROR();
    }

    auto modSize = BN_num_bytes(n);
    auto expSize = BN_num_bytes(e);

    auto modulus = DeferRelease(static_cast<uint8_t*>(OPENSSL_zalloc(modSize)), openssl::AOS_OPENSSL_free);
    if (BN_bn2bin(n, modulus.Get()) < 0) {
        return AOS_ERROR_WRAP(ErrorEnum::eFailed);
    }

    auto exponent = DeferRelease(static_cast<uint8_t*>(OPENSSL_zalloc(expSize)), openssl::AOS_OPENSSL_free);
    if (BN_bn2bin(e, exponent.Get()) < 0) {
        return AOS_ERROR_WRAP(ErrorEnum::eFailed);
    }

    dst.SetValue<RSAPublicKey>(Array<uint8_t>(modulus.Get(), modSize), Array<uint8_t>(exponent.Get(), expSize));

    return ErrorEnum::eNone;
}

Error SetECDSAPubKey(const EVP_PKEY* src, Variant<ECDSAPublicKey, RSAPublicKey>& dst)
{
    // get ecp point
    size_t                                   ecPointSize = 0;
    StaticArray<uint8_t, cECDSAPointDERSize> ecPoint;

    (void)ecPoint.Resize(ecPoint.MaxSize());

    if (EVP_PKEY_get_octet_string_param(src, OSSL_PKEY_PARAM_PUB_KEY, ecPoint.Get(), ecPoint.Size(), &ecPointSize)
        != 1) {
        return OPENSSL_ERROR();
    }

    (void)ecPoint.Resize(ecPointSize);

    // get curve name
    char curveName[cOSSLMaxNameSize] = {};

    if (EVP_PKEY_get_utf8_string_param(src, OSSL_PKEY_PARAM_GROUP_NAME, curveName, cOSSLMaxNameSize, nullptr) <= 0) {
        return OPENSSL_ERROR();
    }

    auto obj = DeferRelease(OBJ_txt2obj(curveName, 0), ASN1_OBJECT_free);
    if (!obj) {
        return OPENSSL_ERROR();
    }

    auto objData    = OBJ_get0_data(obj.Get());
    auto objDataLen = OBJ_length(obj.Get());

    StaticArray<uint8_t, cECDSAParamsOIDSize> groupOID;

    if (auto err = groupOID.Insert(groupOID.begin(), objData, objData + objDataLen); !err.IsNone()) {
        return err;
    }

    dst.SetValue<ECDSAPublicKey>(groupOID, ecPoint);

    return ErrorEnum::eNone;
}

Error ConvertEvpPKey(const EVP_PKEY* src, Variant<ECDSAPublicKey, RSAPublicKey>& dst)
{
    switch (EVP_PKEY_base_id(src)) {
    case EVP_PKEY_RSA:
        return SetRSAPubKey(src, dst);

    case EVP_PKEY_EC:
        return SetECDSAPubKey(src, dst);

    default:
        break;
    }

    LOG_ERR() << "Unsupported certificate public key algorithm: type=" << EVP_PKEY_base_id(src)
              << ", only RSA and ECDSA are supported";

    return AOS_ERROR_WRAP(ErrorEnum::eNotSupported);
}

Error ConvertX509ToDER(const X509* cert, Array<uint8_t>& derBlob)
{
    if (!cert) {
        return AOS_ERROR_WRAP(ErrorEnum::eInvalidArgument);
    }

    int32_t derLen = i2d_X509(cert, nullptr);
    if (derLen <= 0) {
        return AOS_ERROR_WRAP(ErrorEnum::eFailed);
    }

    if (auto err = derBlob.Resize(derLen); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    uint8_t* derBuff = derBlob.Get();

    derLen = i2d_X509(cert, &derBuff);
    if (derLen <= 0) {
        return AOS_ERROR_WRAP(ErrorEnum::eFailed);
    }

    if (auto err = derBlob.Resize(derLen); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error ConvertX509ToAos(X509* cert, x509::Certificate& resultCert)
{
    if (auto err = ConvertX509NameToDer(X509_get_subject_name(cert), resultCert.mSubject); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto err = ConvertX509NameToDer(X509_get_issuer_name(cert), resultCert.mIssuer); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto err = ConvertASN1IntToBN(X509_get_serialNumber(cert), resultCert.mSerial); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto err = ConvertEvpPKey(X509_get_pubkey(cert), resultCert.mPublicKey); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto err = GetSubjectKeyID(cert, resultCert.mSubjectKeyID); !err.IsNone() && !err.Is(ErrorEnum::eNotFound)) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto err = GetAuthorityKeyID(cert, resultCert.mAuthorityKeyID);
        !err.IsNone() && !err.Is(ErrorEnum::eNotFound)) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto err = GetIssuerAltNameURIs(cert, resultCert.mIssuerURLs); !err.IsNone() && !err.Is(ErrorEnum::eNotFound)) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto err = GetSubjectAltNameURIs(cert, resultCert.mSubjectURLs);
        !err.IsNone() && !err.Is(ErrorEnum::eNotFound)) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto err = ConvertASN1Time(X509_get_notBefore(cert), resultCert.mNotBefore); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto err = ConvertASN1Time(X509_get_notAfter(cert), resultCert.mNotAfter); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto err = ConvertX509ToDER(cert, resultCert.mRaw); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    resultCert.mVersion = static_cast<int32_t>(X509_get_version(cert)) + 1;

    if (auto err = GetBasicConstraints(cert, resultCert.mIsCA); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto err = GetKeyUsage(cert, resultCert.mKeyUsage); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error ConvertX509ToPEM(const X509* cer, OSSL_LIB_CTX* libCtx, String& pem)
{
    auto bio = DeferRelease(BIO_new_ex(libCtx, BIO_s_mem()), BIO_free);
    if (!bio) {
        return OPENSSL_ERROR();
    }

    if (PEM_write_bio_X509(bio.Get(), cer) != 1) {
        return OPENSSL_ERROR();
    }

    BUF_MEM* mem = nullptr;
    BIO_get_mem_ptr(bio.Get(), &mem);

    if (mem == nullptr) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    pem.Clear();

    if (auto err = pem.Insert(pem.begin(), mem->data, mem->data + mem->length); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

RetWithError<EVP_PKEY*> GetEvpPublicKey(const RSAPublicKey& pubKey, OSSL_LIB_CTX* libCtx)
{
    auto ctx = DeferRelease(EVP_PKEY_CTX_new_from_name(libCtx, "RSA", nullptr), EVP_PKEY_CTX_free);
    if (!ctx) {
        return {nullptr, OPENSSL_ERROR()};
    }

    EVP_PKEY* pkey = nullptr;

    if (EVP_PKEY_fromdata_init(ctx.Get()) != 1) {
        return {nullptr, OPENSSL_ERROR()};
    }

    auto bld = DeferRelease(OSSL_PARAM_BLD_new(), OSSL_PARAM_BLD_free);
    if (!bld) {
        return {nullptr, OPENSSL_ERROR()};
    }

    auto n = DeferRelease(
        BN_bin2bn(pubKey.GetN().Get(), static_cast<int>(pubKey.GetN().Size()), nullptr), // NOSONAR cpp:M23_058
        BN_free);
    if (!n) {
        return {nullptr, OPENSSL_ERROR()};
    }

    auto e = DeferRelease(
        BN_bin2bn(pubKey.GetE().Get(), static_cast<int>(pubKey.GetE().Size()), nullptr), // NOSONAR cpp:M23_058
        BN_free);
    if (!e) {
        return {nullptr, OPENSSL_ERROR()};
    }

    if (OSSL_PARAM_BLD_push_BN(bld.Get(), OSSL_PKEY_PARAM_RSA_N, n.Get()) != 1
        || OSSL_PARAM_BLD_push_BN(bld.Get(), OSSL_PKEY_PARAM_RSA_E, e.Get()) != 1) {
        return {nullptr, OPENSSL_ERROR()};
    }

    auto params = DeferRelease(OSSL_PARAM_BLD_to_param(bld.Get()), openssl::AOS_OPENSSL_free);
    if (!params) {
        return {nullptr, OPENSSL_ERROR()};
    }

    if (EVP_PKEY_fromdata(ctx.Get(), &pkey, EVP_PKEY_PUBLIC_KEY, params.Get()) != 1) {
        return {nullptr, OPENSSL_ERROR()};
    }

    return {pkey, ErrorEnum::eNone};
}

// Takes OID with stripped tag & length
RetWithError<const char*> GetCurveName(const Array<uint8_t>& rawOID)
{
    auto [fullOID, err] = openssl::GetFullOID(rawOID);
    if (!err.IsNone()) {
        return {nullptr, AOS_ERROR_WRAP(err)};
    }

    const uint8_t* oidPtr = fullOID.Get();

    auto asn1oid = DeferRelease(d2i_ASN1_OBJECT(nullptr, &oidPtr, fullOID.Size()), ASN1_OBJECT_free);
    if (!asn1oid) {
        return {"", OPENSSL_ERROR()};
    }

    int32_t nid = OBJ_obj2nid(asn1oid.Get());
    if (nid == NID_undef) {
        return {"", OPENSSL_ERROR()};
    }

    const char* curveName = OBJ_nid2sn(nid);
    if (!curveName) {
        return {"", OPENSSL_ERROR()};
    }

    return {curveName, ErrorEnum::eNone};
}

RetWithError<EVP_PKEY*> GetEvpPublicKey(const ECDSAPublicKey& pubKey, OSSL_LIB_CTX* libCtx)
{
    auto [curveName, err] = GetCurveName(pubKey.GetECParamsOID());
    if (!err.IsNone()) {
        return {nullptr, err};
    }

    auto octetStr = DeferRelease(ASN1_OCTET_STRING_new(), ASN1_OCTET_STRING_free);
    if (ASN1_OCTET_STRING_set(octetStr.Get(), pubKey.GetECPoint().Get(),
            static_cast<int>(pubKey.GetECPoint().Size())) // NOSONAR cpp:M23_058
        != 1) {
        return {nullptr, OPENSSL_ERROR()};
    }

    auto octetStrBuffer = ASN1_STRING_get0_data(octetStr.Get());
    auto octetStrLen    = ASN1_STRING_length(octetStr.Get());

    OSSL_PARAM params[] = {OSSL_PARAM_construct_utf8_string(
                               OSSL_PKEY_PARAM_GROUP_NAME, const_cast<char*>(curveName), 0), // NOSONAR cpp:M23_090
        OSSL_PARAM_construct_octet_string(
            OSSL_PKEY_PARAM_PUB_KEY, const_cast<uint8_t*>(octetStrBuffer), octetStrLen), // NOSONAR cpp:M23_090
        OSSL_PARAM_construct_end()};

    auto ctx = DeferRelease(EVP_PKEY_CTX_new_from_name(libCtx, "EC", nullptr), EVP_PKEY_CTX_free);
    if (!ctx) {
        return {nullptr, OPENSSL_ERROR()};
    }

    EVP_PKEY* pkey = nullptr;

    if (EVP_PKEY_fromdata_init(ctx.Get()) != 1) {
        return {nullptr, OPENSSL_ERROR()};
    }

    if (EVP_PKEY_fromdata(ctx.Get(), &pkey, EVP_PKEY_PUBLIC_KEY, params) != 1) {
        return {nullptr, OPENSSL_ERROR()};
    }

    return {pkey, ErrorEnum::eNone};
}

RetWithError<EVP_PKEY*> GetEvpPublicKey(const Variant<ECDSAPublicKey, RSAPublicKey>& pubKey, OSSL_LIB_CTX* libCtx)
{
    struct EVP_PKEYConverter : StaticVisitor<RetWithError<EVP_PKEY*>> {
        explicit EVP_PKEYConverter(OSSL_LIB_CTX* ctx)
            : mLibCtx(ctx)
        {
        }

        RetWithError<EVP_PKEY*> Visit(const ECDSAPublicKey& pubKey) const
        {
            return aos::crypto::GetEvpPublicKey(pubKey, mLibCtx);
        }

        RetWithError<EVP_PKEY*> Visit(const RSAPublicKey& pubKey) const
        {
            return aos::crypto::GetEvpPublicKey(pubKey, mLibCtx);
        }

    private:
        OSSL_LIB_CTX* mLibCtx = nullptr;
    };

    return pubKey.ApplyVisitor(EVP_PKEYConverter {libCtx});
}

Error SetPublicKey(const PublicKeyItf& pubKey, X509_REQ* csr, OSSL_LIB_CTX* libCtx)
{
    Error     err;
    EVP_PKEY* pkey = nullptr;

    switch (pubKey.GetKeyType().GetValue()) {
    case KeyTypeEnum::eRSA:
        Tie(pkey, err) = GetEvpPublicKey(static_cast<const RSAPublicKey&>(pubKey), libCtx);
        break;

    case KeyTypeEnum::eECDSA:
        Tie(pkey, err) = GetEvpPublicKey(static_cast<const ECDSAPublicKey&>(pubKey), libCtx);
        break;

    default:
        return AOS_ERROR_WRAP(ErrorEnum::eInvalidArgument);
    }

    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    auto freeEvpPKey = DeferRelease(pkey, EVP_PKEY_free);

    if (X509_REQ_set_pubkey(csr, pkey) != 1) {
        return OPENSSL_ERROR();
    }

    return ErrorEnum::eNone;
}

Error SetPublicKey(const PublicKeyItf& pubKey, X509* cer, OSSL_LIB_CTX* libCtx)
{
    Error     err;
    EVP_PKEY* pkey = nullptr;

    switch (pubKey.GetKeyType().GetValue()) {
    case KeyTypeEnum::eRSA:
        Tie(pkey, err) = GetEvpPublicKey(static_cast<const RSAPublicKey&>(pubKey), libCtx);
        break;

    case KeyTypeEnum::eECDSA:
        Tie(pkey, err) = GetEvpPublicKey(static_cast<const ECDSAPublicKey&>(pubKey), libCtx);
        break;

    default:
        return AOS_ERROR_WRAP(ErrorEnum::eInvalidArgument);
    }

    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    auto freeEvpPKey = DeferRelease(pkey, EVP_PKEY_free);

    if (X509_set_pubkey(cer, pkey) != 1) {
        return OPENSSL_ERROR();
    }

    return ErrorEnum::eNone;
}

UniquePtr<X509_NAME, void (&)(X509_NAME* a)> ConvertDER2X509Name(const Array<uint8_t>& der)
{
    const uint8_t* buf = der.Get();

    return DeferRelease(d2i_X509_NAME(nullptr, &buf, der.Size()), X509_NAME_free);
}

Error SetTime(const Time& src, ASN1_TIME* dst)
{
    auto [timeStr, err] = asn1::ConvertTimeToASN1Str(src);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (ASN1_TIME_set_string_X509(dst, timeStr.CStr()) != 1) {
        return OPENSSL_ERROR();
    }

    return ErrorEnum::eNone;
}

Error SetIssuer(const Array<uint8_t>& derIssuer, X509* cert)
{
    auto issuer = ConvertDER2X509Name(derIssuer);
    if (!issuer) {
        return OPENSSL_ERROR();
    }

    if (X509_set_issuer_name(cert, issuer.Get()) != 1) {
        return OPENSSL_ERROR();
    }

    return ErrorEnum::eNone;
}

Error SetSubject(const Array<uint8_t>& derSubject, X509* cert)
{
    auto subject = ConvertDER2X509Name(derSubject);
    if (!subject) {
        return OPENSSL_ERROR();
    }

    if (X509_set_subject_name(cert, subject.Get()) != 1) {
        return OPENSSL_ERROR();
    }

    return ErrorEnum::eNone;
}

Error SetSerial(const Array<uint8_t>& serial, X509* cert)
{
    ASN1_INTEGER* asn1Serial = nullptr;

    if (serial.IsEmpty()) {
        auto bnSerial = DeferRelease(BN_new(), BN_free);
        if (!bnSerial) {
            return OPENSSL_ERROR();
        }

        if (!BN_rand(bnSerial.Get(), 64, 0, 0)) {
            return OPENSSL_ERROR();
        }

        asn1Serial = BN_to_ASN1_INTEGER(bnSerial.Get(), nullptr);
        if (!asn1Serial) {
            return OPENSSL_ERROR();
        }
    } else {
        auto buf = serial.Get();

        auto bnSerialRaw = DeferRelease(BN_bin2bn(buf, static_cast<int>(serial.Size()), nullptr), // NOSONAR cpp:M23_058
            BN_free);
        if (!bnSerialRaw) {
            return OPENSSL_ERROR();
        }

        asn1Serial = BN_to_ASN1_INTEGER(bnSerialRaw.Get(), nullptr);
        if (!asn1Serial) {
            return OPENSSL_ERROR();
        }
    }

    auto freeSerial = DeferRelease(asn1Serial, ASN1_INTEGER_free);

    if (X509_set_serialNumber(cert, asn1Serial) != 1) {
        return OPENSSL_ERROR();
    }

    return ErrorEnum::eNone;
}

Error SetNotBefore(const Time& notBefore, X509* cert)
{
    auto notBeforeASN1 = DeferRelease(ASN1_UTCTIME_new(), ASN1_TIME_free);

    if (auto err = SetTime(notBefore, notBeforeASN1.Get()); !err.IsNone()) {
        return err;
    }

    if (X509_set_notBefore(cert, notBeforeASN1.Get()) != 1) {
        return OPENSSL_ERROR();
    }

    return ErrorEnum::eNone;
}

Error SetNotAfter(const Time& notAfter, X509* cert)
{
    auto notAfterASN1 = DeferRelease(ASN1_UTCTIME_new(), ASN1_TIME_free);

    if (auto err = SetTime(notAfter, notAfterASN1.Get()); !err.IsNone()) {
        return err;
    }

    if (X509_set_notAfter(cert, notAfterASN1.Get()) != 1) {
        return OPENSSL_ERROR();
    }

    return ErrorEnum::eNone;
}

Error SetSKID(const Array<uint8_t>& derSKID, X509* cert)
{
    auto skid = DeferRelease<ASN1_OCTET_STRING>(nullptr, ASN1_OCTET_STRING_free);

    if (!derSKID.IsEmpty()) {
        const uint8_t* skidBuff = derSKID.Get();

        skid.Reset(d2i_ASN1_OCTET_STRING(nullptr, &skidBuff, derSKID.Size()));
        if (!skid) {
            return OPENSSL_ERROR();
        }
    } else {
        uint8_t  md[EVP_MAX_MD_SIZE] {};
        uint32_t mdLen = 0;

        if (X509_pubkey_digest(cert, EVP_sha1(), md, &mdLen) != 1) { // NOSONAR cpp:S4790 - RFC 5280 keyIdentifier
            return OPENSSL_ERROR();
        }

        skid.Reset(ASN1_OCTET_STRING_new());
        if (!skid) {
            return OPENSSL_ERROR();
        }

        if (ASN1_OCTET_STRING_set(skid.Get(), md, mdLen) != 1) {
            return OPENSSL_ERROR();
        }
    }

    auto skidExt = DeferRelease(X509V3_EXT_i2d(NID_subject_key_identifier, 0, skid.Get()), X509_EXTENSION_free);
    if (!skidExt) {
        return OPENSSL_ERROR();
    }

    if (X509_add_ext(cert, skidExt.Get(), -1) != 1) {
        return OPENSSL_ERROR();
    }

    return ErrorEnum::eNone;
}

Error SetAKID(const Array<uint8_t>& derAKID, X509* cert, const x509::Certificate& parent)
{
    auto akid = DeferRelease<ASN1_OCTET_STRING>(nullptr, ASN1_OCTET_STRING_free);

    if (!derAKID.IsEmpty()) {
        const uint8_t* akidBuff = derAKID.Get();

        akid.Reset(d2i_ASN1_OCTET_STRING(nullptr, &akidBuff, derAKID.Size()));
        if (!akid) {
            return OPENSSL_ERROR();
        }
    } else {
        auto parentCert = DeferRelease<X509>(nullptr, X509_free);

        if (!parent.mRaw.IsEmpty()) {
            auto derBuf = parent.mRaw.Get();

            parentCert.Reset(d2i_X509(nullptr, &derBuf, parent.mRaw.Size()));
            if (!parentCert) {
                return OPENSSL_ERROR();
            }
        }

        uint8_t  md[EVP_MAX_MD_SIZE] {};
        uint32_t mdLen = 0;

        if (auto issuerCert = parentCert ? parentCert.Get() : cert;
            X509_pubkey_digest(issuerCert, EVP_sha1(), md, &mdLen) != 1) { // NOSONAR cpp:S4790 - RFC 5280 keyIdentifier
            return OPENSSL_ERROR();
        }

        akid.Reset(ASN1_OCTET_STRING_new());
        if (!akid) {
            return OPENSSL_ERROR();
        }

        if (ASN1_OCTET_STRING_set(akid.Get(), md, mdLen) != 1) {
            return OPENSSL_ERROR();
        }
    }

    auto ans1akid   = DeferRelease(AUTHORITY_KEYID_new(), AUTHORITY_KEYID_free);
    ans1akid->keyid = akid.Release(); // release akid as AUTHORITY_KEYID takes its ownership

    auto akidExt = DeferRelease(X509V3_EXT_i2d(NID_authority_key_identifier, 0, ans1akid.Get()), X509_EXTENSION_free);
    if (!akidExt) {
        return OPENSSL_ERROR();
    }

    if (X509_add_ext(cert, akidExt.Get(), -1) != 1) {
        return OPENSSL_ERROR();
    }

    return ErrorEnum::eNone;
}

Error SetIssuerAltNameURIs(const Array<StaticString<cURLLen>>& uris, X509* cert)
{
    if (auto extIndex = X509_get_ext_by_NID(cert, NID_issuer_alt_name, -1); extIndex >= 0) {
        return AOS_ERROR_WRAP(ErrorEnum::eAlreadyExist);
    }

    if (uris.IsEmpty()) {
        return ErrorEnum::eNone;
    }

    auto genNames = DeferRelease(
        sk_GENERAL_NAME_new_null(), [](GENERAL_NAMES* names) { sk_GENERAL_NAME_pop_free(names, GENERAL_NAME_free); });
    if (!genNames) {
        return OPENSSL_ERROR();
    }

    for (const auto& uri : uris) {
        auto genName = DeferRelease(GENERAL_NAME_new(), GENERAL_NAME_free);
        if (!genName) {
            return OPENSSL_ERROR();
        }

        auto ia5 = DeferRelease(ASN1_IA5STRING_new(), ASN1_IA5STRING_free);
        if (!ia5) {
            return OPENSSL_ERROR();
        }

        if (!ASN1_STRING_set(ia5.Get(), uri.CStr(), static_cast<int>(uri.Size()))) { // NOSONAR cpp:M23_058
            return OPENSSL_ERROR();
        }

        genName->type                        = GEN_URI;
        genName->d.uniformResourceIdentifier = ia5.Release();

        if (!sk_GENERAL_NAME_push(genNames.Get(), genName.Get())) {
            return OPENSSL_ERROR();
        }

        (void)genName.Release();
    }

    // Create the issuerAltName extension (OID 2.5.29.18)
    auto ianExt = DeferRelease(X509V3_EXT_i2d(NID_issuer_alt_name, 0, genNames.Get()), X509_EXTENSION_free);
    if (!ianExt) {
        return OPENSSL_ERROR();
    }

    if (X509_add_ext(cert, ianExt.Get(), -1) != 1) {
        return OPENSSL_ERROR();
    }

    return ErrorEnum::eNone;
}

RetWithError<EVP_MD_CTX*> CreateSignCtx(const PrivateKeyItf& privKey, OSSL_LIB_CTX* libCtx)
{
    const char* cAosProps = openssl::cAosSignerProvider;

    // Create EVP_PKEY
    auto pKeyCtx
        = DeferRelease(EVP_PKEY_CTX_new_from_name(libCtx, openssl::cAosAlgorithm, cAosProps), EVP_PKEY_CTX_free);
    if (!pKeyCtx) {
        return {nullptr, OPENSSL_ERROR()};
    }

    EVP_PKEY* evpKey = nullptr;

    if (EVP_PKEY_fromdata_init(pKeyCtx.Get()) != 1) {
        return {nullptr, OPENSSL_ERROR()};
    }

    auto* privKeyPtr = const_cast<PrivateKeyItf*>(&privKey); // NOSONAR cpp:M23_090
    if (OSSL_PARAM privKeyParams[] = {OSSL_PARAM_octet_string(openssl::cPKeyParamAosKeyPair,
                                          reinterpret_cast<void*>(privKeyPtr), sizeof(privKeyPtr)),
            OSSL_PARAM_END};
        EVP_PKEY_fromdata(pKeyCtx.Get(), &evpKey, EVP_PKEY_KEYPAIR, privKeyParams) != 1) {
        return {nullptr, OPENSSL_ERROR()};
    }

    auto freePKey = DeferRelease(evpKey, EVP_PKEY_free);

    // Sign
    auto mdCtx = DeferRelease(EVP_MD_CTX_new(), EVP_MD_CTX_free);

    // Use default MD algorithm based on the specified private key.
    if (EVP_DigestSignInit_ex(mdCtx.Get(), nullptr, nullptr, libCtx, cAosProps, evpKey, nullptr) != 1) {
        return {nullptr, OPENSSL_ERROR()};
    }

    return {mdCtx.Release(), ErrorEnum::eNone};
}

Error Sign(const PrivateKeyItf& privKey, X509* cer, OSSL_LIB_CTX* libCtx)
{
    auto [signCtx, err] = CreateSignCtx(privKey, libCtx);
    if (!err.IsNone()) {
        return err;
    }

    auto freeCtx = DeferRelease(signCtx, EVP_MD_CTX_free);

    if (X509_sign_ctx(cer, signCtx) <= 0) {
        return OPENSSL_ERROR();
    }

    return ErrorEnum::eNone;
}

Error CreateClientCert(X509_REQ* csr, EVP_PKEY* caKey, const X509* caCert, OSSL_LIB_CTX* libCtx,
    const Array<uint8_t>& serial, String& clientCertPEM)
{
    auto clientCert = DeferRelease(X509_new_ex(libCtx, nullptr), X509_free);
    if (!clientCert) {
        return OPENSSL_ERROR();
    }

    // Set subject params
    if (X509_set_subject_name(clientCert.Get(), X509_REQ_get_subject_name(csr)) != 1) {
        return OPENSSL_ERROR();
    }

    auto csrPublicKey = DeferRelease(X509_REQ_get_pubkey(csr), EVP_PKEY_free);
    if (!csrPublicKey) {
        return OPENSSL_ERROR();
    }

    if (X509_set_pubkey(clientCert.Get(), csrPublicKey.Get()) != 1) {
        return OPENSSL_ERROR();
    }

    // Set serial
    if (auto err = SetSerial(serial, clientCert.Get()); !err.IsNone()) {
        return err;
    }

    // Set validity period to 1 year
    if (auto notBefore = DeferRelease(ASN1_TIME_set(nullptr, time(nullptr)), ASN1_TIME_free),
        notAfter       = DeferRelease(ASN1_TIME_adj(nullptr, time(nullptr), 365, 0), ASN1_TIME_free);
        X509_set_notBefore(clientCert.Get(), notBefore.Get()) != 1
        || X509_set_notAfter(clientCert.Get(), notAfter.Get()) != 1) {
        return OPENSSL_ERROR();
    }

    // Set CA params
    if (X509_set_issuer_name(clientCert.Get(), X509_get_subject_name(caCert)) != 1) {
        return OPENSSL_ERROR();
    }

    if (X509_sign(clientCert.Get(), caKey, EVP_sha256()) == 0) {
        return OPENSSL_ERROR();
    }

    return ConvertX509ToPEM(clientCert.Get(), libCtx, clientCertPEM);
}

Error ConvertToPEM(const X509_REQ* csr, String& pem)
{
    auto bio = DeferRelease(BIO_new(BIO_s_mem()), BIO_free);
    if (!bio) {
        return OPENSSL_ERROR();
    }

    if (PEM_write_bio_X509_REQ(bio.Get(), csr) != 1) {
        return OPENSSL_ERROR();
    }

    BUF_MEM* mem = nullptr;
    BIO_get_mem_ptr(bio.Get(), &mem);

    if (mem == nullptr) {
        return AOS_ERROR_WRAP(ErrorEnum::eNoMemory);
    }

    pem.Clear();

    if (auto err = pem.Insert(pem.begin(), mem->data, mem->data + mem->length); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error AddTemplParams(const x509::CSR& templ, X509_REQ* csr)
{
    auto subject = ConvertDER2X509Name(templ.mSubject);
    if (!subject) {
        return OPENSSL_ERROR();
    }

    if (X509_REQ_set_subject_name(csr, subject.Get()) != 1) {
        return OPENSSL_ERROR();
    }

    auto extensions = DeferRelease(sk_X509_EXTENSION_new_null(),
        [](X509_EXTENSIONS* extensions) { return sk_X509_EXTENSION_pop_free(extensions, X509_EXTENSION_free); });
    if (!extensions) {
        return OPENSSL_ERROR();
    }

    if (auto err = AddDNSNames(templ.mDNSNames, *extensions); !err.IsNone()) {
        return err;
    }

    if (auto err = AddExtraExtensions(templ.mExtraExtensions, *extensions); !err.IsNone()) {
        return err;
    }

    if (X509_REQ_add_extensions(csr, extensions.Get()) != 1) {
        return OPENSSL_ERROR();
    }

    return ErrorEnum::eNone;
}

Error Sign(const PrivateKeyItf& privKey, X509_REQ* req, OSSL_LIB_CTX* libCtx)
{
    auto [signCtx, err] = CreateSignCtx(privKey, libCtx);
    if (!err.IsNone()) {
        return err;
    }

    auto freeCtx = DeferRelease(signCtx, EVP_MD_CTX_free);

    if (X509_REQ_sign_ctx(req, signCtx) <= 0) {
        return OPENSSL_ERROR();
    }

    return ErrorEnum::eNone;
}

Error SetVerificationOptions(const x509::VerifyOptions& opts, X509_STORE_CTX* store)
{
    if (!opts.mCurrentTime.IsZero()) {
        auto curTime = DeferRelease(ASN1_UTCTIME_new(), ASN1_TIME_free);
        if (!curTime) {
            return OPENSSL_ERROR(); // or appropriate error handling
        }

        if (auto err = SetTime(opts.mCurrentTime, curTime.Get()); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }

        tm tmp = {};
        if (ASN1_TIME_to_tm(curTime.Get(), &tmp) != 1) {
            return OPENSSL_ERROR();
        }

        time_t timeVal = timegm(&tmp);
        if (timeVal == static_cast<time_t>(-1)) {
            return AOS_ERROR_WRAP(ErrorEnum::eInvalidArgument);
        }

        X509_STORE_CTX_set_time(store, 0, timeVal);
        X509_STORE_CTX_set_flags(store, X509_V_FLAG_USE_CHECK_TIME);
    }

    return ErrorEnum::eNone;
}

Error ValidateContainerTag(const asn1::ASN1ParseOptions& opt, int32_t tag, int32_t xclass, int32_t expectedUniversalTag)
{
    if (opt.mTag.HasValue()) {
        if (opt.mTag.GetValue() != tag) {
            return AOS_ERROR_WRAP(Error(ErrorEnum::eFailed, "tag doesn't match"));
        }

        return ErrorEnum::eNone;
    }

    if (!(xclass == V_ASN1_UNIVERSAL && tag == expectedUniversalTag)) {
        return AOS_ERROR_WRAP(Error(ErrorEnum::eFailed, "bad tag for container"));
    }

    return ErrorEnum::eNone;
}

Error ReadContainerElements(const uint8_t* elemPtr, size_t bytesLeft, asn1::ASN1ReaderItf& asn1reader)
{
    while (bytesLeft > 0) {
        int64_t        elemLength = 0;
        int32_t        elemTag    = 0;
        int32_t        elemClass  = 0;
        const uint8_t* nextPtr    = elemPtr;

        int32_t elemRet = ASN1_get_object(&nextPtr, &elemLength, &elemTag, &elemClass, bytesLeft);
        if ((elemRet & cASN1GetObjectError) != 0) {
            return ErrorEnum::eFailed;
        }

        if (elemLength < 0 || elemLength > static_cast<int64_t>(bytesLeft)) {
            return AOS_ERROR_WRAP(Error(ErrorEnum::eFailed, "invalid element length"));
        }

        bool elemConstructed = (elemRet & V_ASN1_CONSTRUCTED) != 0;

        // Element content pointer after header
        const uint8_t* elemContent    = nextPtr;
        auto           elemContentLen = static_cast<size_t>(elemLength);

        auto content = Array<uint8_t>(elemContent, elemContentLen);
        if (auto err = asn1reader.OnASN1Element(asn1::ASN1Value {elemClass, elemTag, elemConstructed, content});
            !err.IsNone()) {
            return err;
        }

        size_t totalElemSize = static_cast<size_t>(elemContent - elemPtr) + elemContentLen;
        if (totalElemSize > bytesLeft) {
            return AOS_ERROR_WRAP(Error(ErrorEnum::eFailed, "element size overflow"));
        }

        elemPtr += totalElemSize;
        bytesLeft -= totalElemSize;
    }

    return ErrorEnum::eNone;
}

asn1::ASN1ParseResult ReadASN1Container(const Array<uint8_t>& data, const asn1::ASN1ParseOptions& opt,
    asn1::ASN1ReaderItf& asn1reader,
    int32_t              expectedUniversalTag) // V_ASN1_SEQUENCE or V_ASN1_SET
{
    if (opt.mOptional && data.IsEmpty()) {
        return {ErrorEnum::eNone, {}};
    }

    const uint8_t* p      = data.Get();
    int64_t        length = 0;
    int32_t        tag    = 0;
    int32_t        xclass = 0;

    auto ret = ASN1_get_object(&p, &length, &tag, &xclass, data.Size());
    if ((ret & cASN1GetObjectError) != 0) {
        return {ErrorEnum::eFailed, {}};
    }

    if (length < 0) {
        return {OPENSSL_ERROR(), {}};
    }

    // Validate tag if specified or default to expected.
    if (auto tagErr = ValidateContainerTag(opt, tag, xclass, expectedUniversalTag); !tagErr.IsNone()) {
        if (opt.mOptional) {
            return {AOS_ERROR_WRAP(ErrorEnum::eNotFound), data};
        }

        return {tagErr, {}};
    }

    if (auto isConstructed = (ret & V_ASN1_CONSTRUCTED) != 0; !isConstructed) {
        return {AOS_ERROR_WRAP(Error(ErrorEnum::eFailed, "expected constructed ASN.1 element")), {}};
    }

    auto offset = static_cast<size_t>(p - data.Get());
    if (data.Size() < length + offset) {
        return {AOS_ERROR_WRAP(ErrorEnum::eNoMemory), {}};
    }

    // Iterate over the elements inside the container
    if (auto err = ReadContainerElements(p, static_cast<size_t>(length), asn1reader); !err.IsNone()) {
        return {err, {}};
    }

    auto remaining = Array<uint8_t>(data.Get() + length + offset, data.Size() - length - offset);
    return {ErrorEnum::eNone, remaining};
}

Error GetOpenSSLError()
{
    return OPENSSL_ERROR();
}

template <typename Cipher>
RetWithError<UniquePtr<AESCipherItf>> MakeAESCipher(
    AllocatorItf* allocator, OSSL_LIB_CTX* libCtx, const Array<uint8_t>& key, const Array<uint8_t>& iv, bool encrypt)
{
    auto cipher = MakeUnique<Cipher>(allocator);
    if (!cipher) {
        return {{}, ErrorEnum::eNoMemory};
    }

    if (auto err = cipher->Init(libCtx, key, iv, encrypt); !err.IsNone()) {
        return {{}, err};
    }

    return {UniquePtr<AESCipherItf>(Move(cipher)), ErrorEnum::eNone};
}

} // namespace

/***********************************************************************************************************************
 * Public
 **********************************************************************************************************************/

OpenSSLCryptoProvider::~OpenSSLCryptoProvider()
{
    (void)mOpenSSLProvider.Unload();
    OSSL_LIB_CTX_free(mLibCtx);
}

Error OpenSSLCryptoProvider::Init(AllocatorItf& allocator)
{
    LOG_DBG() << "Init OpenSSL crypto provider";

    mAllocator = &allocator;

    mLibCtx = OSSL_LIB_CTX_new();
    if (!mLibCtx) {
        return OPENSSL_ERROR();
    }

    if (auto err = mOpenSSLProvider.Load(mLibCtx); !err.IsNone()) {
        return err;
    }

    return ErrorEnum::eNone;
}

Error OpenSSLCryptoProvider::CreateCertificate(
    const x509::Certificate& templ, const x509::Certificate& parent, const PrivateKeyItf& privKey, String& pemCert)
{
    LOG_DBG() << "Create certificate";

    auto cert = DeferRelease(X509_new_ex(mLibCtx, nullptr), X509_free);
    if (!cert) {
        return OPENSSL_ERROR();
    }

    if (auto err = SetPublicKey(privKey.GetPublic(), cert.Get(), mLibCtx); !err.IsNone()) {
        return err;
    }

    auto& issuer = !parent.mSubject.IsEmpty() ? parent.mSubject : templ.mIssuer;
    if (auto err = SetIssuer(issuer, cert.Get()); !err.IsNone()) {
        return err;
    }

    if (auto err = SetSubject(templ.mSubject, cert.Get()); !err.IsNone()) {
        return err;
    }

    if (auto err = SetSerial(templ.mSerial, cert.Get()); !err.IsNone()) {
        return err;
    }

    if (auto err = SetNotBefore(templ.mNotBefore, cert.Get()); !err.IsNone()) {
        return err;
    }

    if (auto err = SetNotAfter(templ.mNotAfter, cert.Get()); !err.IsNone()) {
        return err;
    }

    if (auto err = SetSKID(templ.mSubjectKeyID, cert.Get()); !err.IsNone()) {
        return err;
    }

    const auto& akid = !parent.mSubjectKeyID.IsEmpty() ? parent.mSubjectKeyID : templ.mAuthorityKeyID;
    if (auto err = SetAKID(akid, cert.Get(), parent); !err.IsNone()) {
        return err;
    }

    if (auto err = SetIssuerAltNameURIs(templ.mIssuerURLs, cert.Get()); !err.IsNone()) {
        return err;
    }

    if (auto err = Sign(privKey, cert.Get(), mLibCtx); !err.IsNone()) {
        return err;
    }

    if (auto err = ConvertX509ToPEM(cert.Get(), mLibCtx, pemCert); !err.IsNone()) {
        return err;
    }

    return ErrorEnum::eNone;
}

Error OpenSSLCryptoProvider::CreateClientCert(const String& csrPEM, const String& caKeyPEM, const String& caCertPEM,
    const Array<uint8_t>& serial, String& clientCert)
{
    LOG_DBG() << "Create client certificate";

    // Parse CSR
    auto bioCsr = DeferRelease(
        BIO_new_mem_buf(csrPEM.CStr(), static_cast<int>(csrPEM.Size())), BIO_free); // NOSONAR cpp:M23_058
    if (!bioCsr) {
        return ErrorEnum::eFailed;
    }

    auto csr = DeferRelease(PEM_read_bio_X509_REQ(bioCsr.Get(), nullptr, nullptr, nullptr), X509_REQ_free);
    if (!csr) {
        return ErrorEnum::eFailed;
    }

    // Parse CA Private Key
    auto bioCaKey = DeferRelease(
        BIO_new_mem_buf(caKeyPEM.CStr(), static_cast<int>(caKeyPEM.Size())), BIO_free); // NOSONAR cpp:M23_058
    if (!bioCaKey) {
        return ErrorEnum::eFailed;
    }

    auto caKey = DeferRelease(
        PEM_read_bio_PrivateKey_ex(bioCaKey.Get(), nullptr, nullptr, nullptr, mLibCtx, nullptr), EVP_PKEY_free);
    if (!caKey) {
        return ErrorEnum::eFailed;
    }

    // Parse CA Certificate
    auto bioCaCert = DeferRelease(
        BIO_new_mem_buf(caCertPEM.CStr(), static_cast<int>(caCertPEM.Size())), BIO_free); // NOSONAR cpp:M23_058
    if (!bioCaCert) {
        return ErrorEnum::eFailed;
    }

    auto caCert = DeferRelease(PEM_read_bio_X509(bioCaCert.Get(), nullptr, nullptr, nullptr), X509_free);
    if (!caCert) {
        return ErrorEnum::eFailed;
    }

    return aos::crypto::CreateClientCert(csr.Get(), caKey.Get(), caCert.Get(), mLibCtx, serial, clientCert);
}

Error OpenSSLCryptoProvider::PEMToX509Certs(const String& pemBlob, Array<x509::Certificate>& resultCerts)
{
    LOG_DBG() << "Convert certs from PEM to x509";

    auto bio = DeferRelease(
        BIO_new_mem_buf(pemBlob.CStr(), static_cast<int>(pemBlob.Size())), BIO_free); // NOSONAR cpp:M23_058
    if (!bio) {
        return ErrorEnum::eFailed;
    }

    X509* cert = nullptr;
    while ((cert = PEM_read_bio_X509(bio.Get(), nullptr, nullptr, nullptr)) != nullptr) {
        auto freeCert = DeferRelease(cert, X509_free);

        if (auto err = resultCerts.EmplaceBack(); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }

        auto& resultCert = resultCerts.Back();

        if (auto err = ConvertX509ToAos(cert, resultCert); !err.IsNone()) {
            return err;
        }
    }

    const char* cPEMHeader = "-----BEGIN CERTIFICATE-----";

    size_t  certCount = 0;
    int32_t i         = 0;

    for (;;) {
        auto [certStart, err] = pemBlob.FindSubstr(i, cPEMHeader);
        if (!err.IsNone()) {
            break;
        }

        certCount++;
        i = static_cast<int32_t>(certStart + 1);
    }

    if (certCount != resultCerts.Size()) {
        return AOS_ERROR_WRAP(ErrorEnum::eInvalidArgument);
    }

    return ErrorEnum::eNone;
}

Error OpenSSLCryptoProvider::X509CertToPEM(const x509::Certificate& certificate, String& pemCert)
{
    LOG_DBG() << "Convert certs from x509 to PEM";

    auto derBuf = certificate.mRaw.Get();

    auto cert = DeferRelease(d2i_X509(nullptr, &derBuf, certificate.mRaw.Size()), X509_free);
    if (!cert) {
        return OPENSSL_ERROR();
    }

    if (auto err = ConvertX509ToPEM(cert.Get(), mLibCtx, pemCert); !err.IsNone()) {
        return err;
    }

    return ErrorEnum::eNone;
}

Error OpenSSLCryptoProvider::DERToX509Cert(const Array<uint8_t>& derBlob, x509::Certificate& resultCert)
{
    LOG_DBG() << "Convert certs from DER to x509";

    auto derBuf = derBlob.Get();

    auto cert = DeferRelease(d2i_X509(nullptr, &derBuf, derBlob.Size()), X509_free);
    if (!cert) {
        return OPENSSL_ERROR();
    }

    return ConvertX509ToAos(cert.Get(), resultCert);
}

Error OpenSSLCryptoProvider::CreateCSR(const x509::CSR& templ, const PrivateKeyItf& privKey, String& pemCSR)
{
    LOG_DBG() << "Create CSR";

    auto csr = DeferRelease(X509_REQ_new_ex(mLibCtx, nullptr), X509_REQ_free);
    if (!csr) {
        return OPENSSL_ERROR();
    }

    if (auto err = AddTemplParams(templ, csr.Get()); !err.IsNone()) {
        return err;
    }

    if (auto err = SetPublicKey(privKey.GetPublic(), csr.Get(), mLibCtx); !err.IsNone()) {
        return err;
    }

    if (auto err = Sign(privKey, csr.Get(), mLibCtx); !err.IsNone()) {
        return err;
    }

    return ConvertToPEM(csr.Get(), pemCSR);
}

RetWithError<SharedPtr<PrivateKeyItf>> OpenSSLCryptoProvider::PEMToX509PrivKey(const String& pemBlob)
{
    LOG_ERR() << "Create private key from PEM";

    auto bio = DeferRelease(
        BIO_new_mem_buf(pemBlob.Get(), static_cast<int>(pemBlob.Size())), BIO_free); // NOSONAR cpp:M23_058
    if (!bio) {
        return {{}, OPENSSL_ERROR()};
    }

    auto pkey = DeferRelease(PEM_read_bio_PrivateKey(bio.Get(), nullptr, nullptr, nullptr), EVP_PKEY_free);
    if (!pkey) {
        return {{}, OPENSSL_ERROR()};
    }

    if (auto type = EVP_PKEY_base_id(pkey.Get()); type == EVP_PKEY_RSA) {
        auto res = MakeShared<OpenSSLRSAPrivKey>(mAllocator);
        if (!res) {
            return {{}, ErrorEnum::eNoMemory};
        }

        if (auto err = res->Init(pkey.Get()); !err.IsNone()) {
            return {{}, err};
        }

        (void)pkey.Release();

        return {res, ErrorEnum::eNone};
    }

    return {{}, ErrorEnum::eNotSupported};
}

Error OpenSSLCryptoProvider::ASN1EncodeDN(const String& commonName, Array<uint8_t>& result)
{
    auto name = DeferRelease(X509_NAME_new(), X509_NAME_free);
    if (!name) {
        return ErrorEnum::eNone;
    }

    static constexpr auto cDelims = ",/";

    // Split the subject name into entries separated by comma or slash
    for (size_t i = 0, j = 0; i < commonName.Size(); i = j + 1) { // NOSONAR cpp:S886 - while-loop rewrite needs the
                                                                  // same update repeated on every continue path
        Error err;

        // Find next cn entry
        Tie(j, err) = commonName.FindAny(i, cDelims);
        if (!err.IsNone()) {
            j = commonName.Size();
        }

        StaticString<cOSSLMaxNameSize> entry;

        err = entry.Insert(entry.begin(), commonName.Get() + i, commonName.Get() + j);
        if (!err.IsNone()) {
            return AOS_ERROR_WRAP(ErrorEnum::eFailed);
        }

        if (entry.Trim(" ").IsEmpty()) {
            continue;
        }

        // Split cn kev/value
        int32_t pos   = 0;
        Tie(pos, err) = entry.FindAny(0, "=");
        if (!err.IsNone()) {
            return AOS_ERROR_WRAP(ErrorEnum::eInvalidArgument);
        }

        StaticString<cOSSLMaxNameSize> key;
        StaticString<cOSSLMaxNameSize> value;

        if (auto keyErr = key.Insert(key.begin(), entry.begin(), entry.begin() + pos); !keyErr.IsNone()) {
            return AOS_ERROR_WRAP(ErrorEnum::eFailed);
        }

        if (auto valueErr = value.Insert(value.begin(), entry.begin() + pos + 1, entry.end()); !valueErr.IsNone()) {
            return AOS_ERROR_WRAP(ErrorEnum::eFailed);
        }

        (void)key.Trim(" ");
        (void)value.Trim(" ");

        // Add entry to X509_NAME
        auto nid = OBJ_txt2nid(key.CStr());
        if (nid == NID_undef) {
            return AOS_ERROR_WRAP(ErrorEnum::eInvalidArgument);
        }

        auto res = X509_NAME_add_entry_by_NID(
            name.Get(), nid, MBSTRING_UTF8, (uint8_t*)value.CStr(), -1, -1, 0); // NOSONAR cpp:M23_090
        if (res != 1) {
            return OPENSSL_ERROR();
        }
    }

    const uint8_t* der    = nullptr;
    size_t         derLen = 0;

    if (X509_NAME_get0_der(name.Get(), &der, &derLen) != 1) {
        return OPENSSL_ERROR();
    }

    result.Clear();

    if (auto err = result.Insert(result.begin(), der, der + derLen); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error OpenSSLCryptoProvider::ASN1DecodeDN(const Array<uint8_t>& dn, String& result)
{
    const uint8_t* dnBuff = dn.Get();

    auto name = DeferRelease(d2i_X509_NAME(nullptr, &dnBuff, dn.Size()), X509_NAME_free);
    if (!name) {
        return ErrorEnum::eNone;
    }

    auto buf = DeferRelease(X509_NAME_oneline(name.Get(), nullptr, 0), openssl::AOS_OPENSSL_free);
    if (!buf) {
        return OPENSSL_ERROR();
    }

    if (auto err = result.Assign(buf.Get()); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    // To be compatible with MBedTLS implementation replace separators with ", "
    // and remove leading "/"
    if (auto err = result.LeftTrim("/").Replace("/", ", "); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error OpenSSLCryptoProvider::ASN1EncodeObjectIds(const Array<asn1::ObjectIdentifier>& src, Array<uint8_t>& asn1Value)
{
    auto oids
        = DeferRelease(SEQ_OID_new(), [](SEQ_OID* oids) { return sk_ASN1_OBJECT_pop_free(oids, ASN1_OBJECT_free); });

    for (const auto& oid : src) {
        auto obj = OBJ_txt2obj(oid.CStr(), 0);

        if (sk_ASN1_OBJECT_push(oids.Get(), obj) == 0) {
            return AOS_ERROR_WRAP(ErrorEnum::eFailed);
        }
    }

    uint8_t* buf = nullptr;
    auto     len = i2d_SEQ_OID(oids.Get(), &buf);

    if (len <= 0 || buf == nullptr) {
        return AOS_ERROR_WRAP(ErrorEnum::eFailed);
    }

    asn1Value.Clear();

    auto err = asn1Value.Insert(asn1Value.begin(), buf, buf + len);
    OPENSSL_free(buf);

    if (!err.IsNone()) {
        return err;
    }

    return ErrorEnum::eNone;
}

Error OpenSSLCryptoProvider::ASN1EncodeBigInt(const Array<uint8_t>& number, Array<uint8_t>& asn1Value)
{
    auto bn = DeferRelease(
        BN_signed_bin2bn(number.Get(), static_cast<int>(number.Size()), nullptr), BN_free); // NOSONAR cpp:M23_058
    if (!bn) {
        return OPENSSL_ERROR();
    }

    auto asn1Int = DeferRelease(BN_to_ASN1_INTEGER(bn.Get(), nullptr), ASN1_INTEGER_free);
    if (!asn1Int) {
        return OPENSSL_ERROR();
    }

    uint8_t* buf = nullptr;
    auto     len = i2d_ASN1_INTEGER(asn1Int.Get(), &buf);
    if (len <= 0) {
        return OPENSSL_ERROR();
    }

    auto releaseBuf = DeferRelease(buf, openssl::AOS_OPENSSL_free);

    if (auto err = asn1Value.Insert(asn1Value.begin(), buf, buf + len); !err.IsNone()) {
        return err;
    }

    return ErrorEnum::eNone;
}

Error OpenSSLCryptoProvider::ASN1EncodeDERSequence(const Array<Array<uint8_t>>& items, Array<uint8_t>& asn1Value)
{
    auto sequence = DeferRelease(ASN1_SEQUENCE_ANY_new(),
        [](ASN1_SEQUENCE_ANY* sequence) { return sk_ASN1_TYPE_pop_free(sequence, ASN1_TYPE_free); });

    for (const auto& item : items) {
        const uint8_t* buff = item.Get();

        auto type = d2i_ASN1_TYPE(nullptr, &buff, item.Size());
        if (!type) {
            return OPENSSL_ERROR();
        }

        if (sk_ASN1_TYPE_push(sequence.Get(), type) == 0) {
            return AOS_ERROR_WRAP(ErrorEnum::eFailed);
        }
    }

    uint8_t* buf = nullptr;

    auto len = i2d_ASN1_SEQUENCE_ANY(sequence.Get(), &buf);
    if (len <= 0) {
        return OPENSSL_ERROR();
    }

    auto releaseBuf = DeferRelease(buf, openssl::AOS_OPENSSL_free);

    if (auto err = asn1Value.Insert(asn1Value.begin(), buf, buf + len); !err.IsNone()) {
        return err;
    }

    return ErrorEnum::eNone;
}

Error OpenSSLCryptoProvider::ASN1DecodeOctetString(const Array<uint8_t>& src, Array<uint8_t>& result)
{
    const uint8_t* data   = src.Get();
    int64_t        xlen   = 0;
    int32_t        tag    = 0;
    int32_t        xclass = 0;

    if (auto ret = ASN1_get_object(&data, &xlen, &tag, &xclass, src.Size()); ret != 0) {
        return OPENSSL_ERROR();
    }

    if (tag != V_ASN1_OCTET_STRING) {
        return AOS_ERROR_WRAP(ErrorEnum::eInvalidArgument);
    }

    result.Clear();

    if (auto err = result.Insert(result.begin(), data, data + xlen); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

Error OpenSSLCryptoProvider::ASN1DecodeOID(const Array<uint8_t>& inOID, Array<uint8_t>& result)
{
    const uint8_t* data   = inOID.Get();
    int64_t        xlen   = 0;
    int32_t        tag    = 0;
    int32_t        xclass = 0;

    if (auto ret = ASN1_get_object(&data, &xlen, &tag, &xclass, inOID.Size()); ret != 0) {
        return OPENSSL_ERROR();
    }

    if (tag != V_ASN1_OBJECT) {
        return AOS_ERROR_WRAP(ErrorEnum::eInvalidArgument);
    }

    result.Clear();

    if (auto err = result.Insert(result.begin(), data, data + xlen); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    return ErrorEnum::eNone;
}

RetWithError<UniquePtr<HashItf>> OpenSSLCryptoProvider::CreateHash(const Hash& algorithm)
{
    if (algorithm == HashEnum::eNone) {
        return {{}, AOS_ERROR_WRAP(ErrorEnum::eInvalidArgument)};
    }

    auto hasher = MakeUnique<OpenSSLHash>(mAllocator);
    if (!hasher) {
        return {{}, ErrorEnum::eNoMemory};
    }

    if (auto err = hasher->Init(mLibCtx, algorithm.ToString().CStr()); !err.IsNone()) {
        return {{}, err};
    }

    return {UniquePtr<HashItf>(Move(hasher)), ErrorEnum::eNone};
}

RetWithError<uint64_t> OpenSSLCryptoProvider::RandInt(uint64_t maxValue)
{
    uint64_t result = 0;

    if (RAND_priv_bytes_ex(mLibCtx, reinterpret_cast<uint8_t*>(&result), sizeof(result), cRNGStrength) != 1) {
        return {0, OPENSSL_ERROR()};
    }

    return result % maxValue;
}

Error OpenSSLCryptoProvider::RandBuffer(Array<uint8_t>& buffer, size_t size)
{
    if (size == 0) {
        size = buffer.MaxSize();
    }

    (void)buffer.Resize(size);

    if (RAND_priv_bytes_ex(mLibCtx, buffer.Get(), static_cast<int32_t>(size), cRNGStrength) != 1) {
        return OPENSSL_ERROR();
    }

    return ErrorEnum::eNone;
}

RetWithError<uuid::UUID> OpenSSLCryptoProvider::CreateUUIDv4()
{
    constexpr auto cUUIDVersion = 4;

    uuid::UUID uuid;

    if (auto err = RandBuffer(uuid, uuid.MaxSize()); !err.IsNone()) {
        return {{}, AOS_ERROR_WRAP(err)};
    }

    // The version of the UUID will be the lower 4 bits of cUUIDVersion
    uuid[6] = (uuid[6] & 0x0f) | static_cast<uint8_t>((cUUIDVersion & 0xf) << 4);
    uuid[8] = (uuid[8] & 0x3f) | 0x80; // RFC 4122 variant

    return uuid;
}

RetWithError<uuid::UUID> OpenSSLCryptoProvider::CreateUUIDv5(const uuid::UUID& space, const Array<uint8_t>& name)
{
    constexpr auto cUUIDVersion = 5;

    StaticArray<uint8_t, cSHA1InputDataSize> buffer = space;

    if (auto err = buffer.Insert(buffer.end(), name.begin(), name.end()); !err.IsNone()) {
        return {{}, AOS_ERROR_WRAP(err)};
    }

    StaticArray<uint8_t, cSHA1DigestSize> sha1;

    (void)sha1.Resize(sha1.MaxSize());

    (void)SHA1(buffer.Get(), buffer.Size(), sha1.Get()); // NOSONAR cpp:S4790 - SHA-1 is mandated by RFC 4122 for UUIDv5

    // copy lowest 16 bytes
    uuid::UUID result = Array<uint8_t>(sha1.Get(), uuid::cUUIDSize);

    // The version of the UUID will be the lower 4 bits of cUUIDVersion
    result[6] = (result[6] & 0x0f) | static_cast<uint8_t>((cUUIDVersion & 0xf) << 4);
    result[8] = (result[8] & 0x3f) | 0x80; // RFC 4122 variant

    return result;
}

RetWithError<UniquePtr<AESCipherItf>> OpenSSLCryptoProvider::CreateAESCipher(
    const String& mode, const Array<uint8_t>& key, const Array<uint8_t>& iv, bool encrypt)
{
    if (mode == "CBC") {
        return MakeAESCipher<OpenSSLAESCBCCipher>(mAllocator, mLibCtx, key, iv, encrypt);
    }

    if (mode == "GCM") {
        return MakeAESCipher<OpenSSLAESGCMCipher>(mAllocator, mLibCtx, key, iv, encrypt);
    }

    return {{}, AOS_ERROR_WRAP(ErrorEnum::eNotSupported)};
}

RetWithError<UniquePtr<AESCipherItf>> OpenSSLCryptoProvider::CreateAESEncoder(
    const String& mode, const Array<uint8_t>& key, const Array<uint8_t>& iv)
{
    return CreateAESCipher(mode, key, iv, true);
}

RetWithError<UniquePtr<AESCipherItf>> OpenSSLCryptoProvider::CreateAESDecoder(
    const String& mode, const Array<uint8_t>& key, const Array<uint8_t>& iv)
{
    return CreateAESCipher(mode, key, iv, false);
}

Error OpenSSLCryptoProvider::Verify(const Variant<ECDSAPublicKey, RSAPublicKey>& pubKey, const Hash& hashFunc,
    const x509::Padding& padding, const Array<uint8_t>& digest, const Array<uint8_t>& signature)
{
    auto [pkey, err] = GetEvpPublicKey(pubKey, mLibCtx);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    auto nid = openssl::ConvertHashAlgToNID(hashFunc);
    if (nid == NID_undef) {
        return AOS_ERROR_WRAP(ErrorEnum::eNotSupported);
    }

    const EVP_MD* md = EVP_get_digestbynid(nid);
    if (!md) {
        return OPENSSL_ERROR();
    }

    EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new(pkey, nullptr);
    if (!ctx) {
        return OPENSSL_ERROR();
    }
    auto ctxGuard = DeferRelease(ctx, EVP_PKEY_CTX_free);

    if (EVP_PKEY_verify_init(ctx) <= 0) {
        return OPENSSL_ERROR();
    }

    if (auto keyType = EVP_PKEY_base_id(pkey); keyType == EVP_PKEY_RSA) {
        int32_t opensslPadding = -1;
        if (padding == x509::PaddingEnum::ePKCS1v1_5) {
            opensslPadding = RSA_PKCS1_PADDING;
        } else if (padding == x509::PaddingEnum::ePSS) {
            opensslPadding = RSA_PKCS1_PSS_PADDING;
        } else {
            return AOS_ERROR_WRAP(ErrorEnum::eInvalidArgument);
        }

        if (EVP_PKEY_CTX_set_rsa_padding(ctx, opensslPadding) <= 0) {
            return OPENSSL_ERROR();
        }

        // For RSA, set the signature hash algorithm (needed for PSS, and PKCS1)
        if (EVP_PKEY_CTX_set_signature_md(ctx, md) <= 0) {
            return OPENSSL_ERROR();
        }
    } else if (keyType == EVP_PKEY_EC) {
        // ECDSA doesn't use padding
        if (padding != x509::PaddingEnum::eNone) {
            return AOS_ERROR_WRAP(ErrorEnum::eInvalidArgument);
        }
    } else {
        return AOS_ERROR_WRAP(ErrorEnum::eInvalidArgument);
    }

    if (auto ret = EVP_PKEY_verify(ctx, signature.Get(), signature.Size(), digest.Get(), digest.Size()); ret != 1) {
        return AOS_ERROR_WRAP(Error(ErrorEnum::eFailed, "verification failed"));
    }

    return ErrorEnum::eNone;
}

Error OpenSSLCryptoProvider::Verify(const Array<x509::Certificate>& rootCerts,
    const Array<x509::Certificate>& intermCerts, const x509::VerifyOptions& options, const x509::Certificate& cert)
{
    if (rootCerts.IsEmpty()) {
        return AOS_ERROR_WRAP(Error(ErrorEnum::eInvalidArgument, "no root certificates"));
    }

    // Create X509_STORE and add root certificates to it.
    auto store = DeferRelease(X509_STORE_new(), X509_STORE_free);
    if (!store) {
        return OPENSSL_ERROR();
    }

    for (const auto& root : rootCerts) {
        auto derBuf = root.mRaw.Get();

        auto rootCert = DeferRelease(d2i_X509(nullptr, &derBuf, root.mRaw.Size()), X509_free);
        if (!rootCert) {
            return OPENSSL_ERROR();
        }

        if (X509_STORE_add_cert(store.Get(), rootCert.Get()) != 1) {
            return OPENSSL_ERROR();
        }
    }

    // Create certificate chain (intermediate certs).
    auto chain = DeferRelease(sk_X509_new_null(), [](STACK_OF(X509) * stack) { sk_X509_pop_free(stack, X509_free); });
    if (!chain) {
        return OPENSSL_ERROR();
    }

    for (const auto& interm : intermCerts) {
        auto derBuf = interm.mRaw.Get();

        auto intermCert = DeferRelease(d2i_X509(nullptr, &derBuf, interm.mRaw.Size()), X509_free);
        if (!intermCert) {
            return OPENSSL_ERROR();
        }

        if (sk_X509_push(chain.Get(), intermCert.Get()) == 0) {
            return OPENSSL_ERROR();
        }

        (void)intermCert.Release();
    }

    // Create context
    auto certDerBuf  = cert.mRaw.Get();
    auto opensslCert = DeferRelease(d2i_X509(nullptr, &certDerBuf, cert.mRaw.Size()), X509_free);
    if (!opensslCert) {
        return OPENSSL_ERROR();
    }

    auto ctx = DeferRelease(X509_STORE_CTX_new(), X509_STORE_CTX_free);
    if (!ctx) {
        return OPENSSL_ERROR();
    }

    if (X509_STORE_CTX_init(ctx.Get(), store.Get(), opensslCert.Get(), chain.Get()) != 1) {
        return OPENSSL_ERROR();
    }

    if (auto err = SetVerificationOptions(options, ctx.Get()); !err.IsNone()) {
        return OPENSSL_ERROR();
    }

    // Perform the verification
    if (X509_verify_cert(ctx.Get()) != 1) {
        const int32_t err    = X509_STORE_CTX_get_error(ctx.Get());
        const char*   errMsg = X509_verify_cert_error_string(err);

        return AOS_ERROR_WRAP(Error(ErrorEnum::eFailed, errMsg));
    }

    return ErrorEnum::eNone;
}

asn1::ASN1ParseResult OpenSSLCryptoProvider::ReadStruct(
    const Array<uint8_t>& data, const asn1::ASN1ParseOptions& opt, asn1::ASN1ReaderItf& asn1reader)
{
    if (opt.mOptional && data.IsEmpty()) {
        return {ErrorEnum::eNone, {}};
    }

    const uint8_t* p      = data.Get();
    int64_t        length = 0;
    int32_t        tag    = 0;
    int32_t        xclass = 0;

    auto ret = ASN1_get_object(&p, &length, &tag, &xclass, data.Size());
    if ((ret & cASN1GetObjectError) != 0) {
        return {ErrorEnum::eFailed, {}};
    }

    if (length < 0) {
        return {OPENSSL_ERROR(), {}};
    }

    // Validate tag if specified; otherwise accept SEQUENCE or SET universal tags.
    Error tagErr;
    if (opt.mTag.HasValue()) {
        if (opt.mTag.GetValue() != tag) {
            tagErr = AOS_ERROR_WRAP(Error(ErrorEnum::eFailed, "tag doesn't match"));
        }
    } else {
        if (!((xclass == V_ASN1_UNIVERSAL) && (tag == V_ASN1_SEQUENCE || tag == V_ASN1_SET))) {
            tagErr = AOS_ERROR_WRAP(Error(ErrorEnum::eFailed, "bad tag for struct"));
        }
    }

    if (!tagErr.IsNone()) {
        if (opt.mOptional) {
            return {AOS_ERROR_WRAP(ErrorEnum::eNotFound), data};
        } else {
            return {tagErr, {}};
        }
    }

    bool isConstructed = (ret & V_ASN1_CONSTRUCTED) != 0;
    if (!isConstructed) {
        return {AOS_ERROR_WRAP(Error(ErrorEnum::eFailed, "expected constructed ASN.1 element")), {}};
    }

    // Verify sufficient data size.
    auto offset = static_cast<size_t>(p - data.Get());
    if (data.Size() < length + offset) {
        return {AOS_ERROR_WRAP(Error(ErrorEnum::eFailed, "insufficient data size for ASN.1 content")), {}};
    }

    // Pass the content to the ASN.1 reader.
    auto content = Array<uint8_t>(p, static_cast<size_t>(length));
    if (auto err = asn1reader.OnASN1Element(asn1::ASN1Value {xclass, tag, isConstructed, content}); !err.IsNone()) {
        return {err, {}};
    }

    // Return remaining data.
    auto remaining = Array<uint8_t>(data.Get() + length + offset, data.Size() - length - offset);

    return {ErrorEnum::eNone, remaining};
}

asn1::ASN1ParseResult OpenSSLCryptoProvider::ReadSequence(
    const Array<uint8_t>& data, const asn1::ASN1ParseOptions& opt, asn1::ASN1ReaderItf& asn1reader)
{
    return ReadASN1Container(data, opt, asn1reader, V_ASN1_SEQUENCE);
}

asn1::ASN1ParseResult OpenSSLCryptoProvider::ReadSet(
    const Array<uint8_t>& data, const asn1::ASN1ParseOptions& opt, asn1::ASN1ReaderItf& asn1reader)
{
    return ReadASN1Container(data, opt, asn1reader, V_ASN1_SET);
}

asn1::ASN1ParseResult OpenSSLCryptoProvider::ReadInteger(
    const Array<uint8_t>& data, const asn1::ASN1ParseOptions& opt, int32_t& value)
{
    if (opt.mOptional && data.IsEmpty()) {
        return {ErrorEnum::eNotFound, data};
    }

    const uint8_t* p   = data.Get();
    auto           len = static_cast<int64_t>(data.Size());

    auto ai = DeferRelease(d2i_ASN1_INTEGER(nullptr, &p, len), ASN1_INTEGER_free);
    if (!ai) {
        if (opt.mOptional) {
            value = 0;

            return {ErrorEnum::eNotFound, data};
        } else {
            return {OPENSSL_ERROR(), {}};
        }
    }

    value = static_cast<int32_t>(ASN1_INTEGER_get(ai.Get()));

    // Return remaining data.
    auto remaining = Array<uint8_t>(p, data.Get() + len - p);
    return {ErrorEnum::eNone, remaining};
}

asn1::ASN1ParseResult OpenSSLCryptoProvider::ReadBigInt(
    const Array<uint8_t>& data, const asn1::ASN1ParseOptions& opt, Array<uint8_t>& result)
{
    if (opt.mOptional && data.IsEmpty()) {
        return {ErrorEnum::eNotFound, data};
    }

    const uint8_t* p   = data.Get();
    auto           len = static_cast<int64_t>(data.Size());

    auto ai = DeferRelease(d2i_ASN1_INTEGER(nullptr, &p, len), ASN1_INTEGER_free);
    if (!ai) {
        if (opt.mOptional) {
            result.Clear();

            return {ErrorEnum::eNotFound, data};
        } else {
            return {OPENSSL_ERROR(), {}};
        }
    }

    auto bn = DeferRelease(ASN1_INTEGER_to_BN(ai.Get(), nullptr), BN_free);
    if (!bn.Get()) {
        return {OPENSSL_ERROR(), {}};
    }

    auto numBytes = BN_num_bytes(bn.Get());
    if (auto err = result.Resize(numBytes); !err.IsNone()) {
        return {err, {}};
    }

    (void)BN_bn2bin(bn.Get(), result.Get());

    // Return remaining data.
    auto remaining = Array<uint8_t>(p, data.Get() + len - p);

    return {ErrorEnum::eNone, remaining};
}

asn1::ASN1ParseResult OpenSSLCryptoProvider::ReadOID(
    const Array<uint8_t>& data, const asn1::ASN1ParseOptions& opt, asn1::ObjectIdentifier& oid)
{
    if (opt.mOptional && data.IsEmpty()) {
        return {ErrorEnum::eNotFound, data};
    }

    const uint8_t* p   = data.Get();
    auto           len = static_cast<int64_t>(data.Size());

    auto obj = DeferRelease(d2i_ASN1_OBJECT(nullptr, &p, len), ASN1_OBJECT_free);
    if (!obj) {
        if (opt.mOptional) {
            oid.Clear();

            return {ErrorEnum::eNotFound, data};
        } else {
            return {OPENSSL_ERROR(), {}};
        }
    }

    int32_t txtLen = OBJ_obj2txt(nullptr, 0, obj.Get(), 1 /* numeric dotted-decimal format */);
    if (txtLen <= 0) {
        return {OPENSSL_ERROR(), {}};
    }

    if (auto err = oid.Resize(txtLen); !err.IsNone()) {
        return {AOS_ERROR_WRAP(err), {}};
    }

    if (OBJ_obj2txt(oid.Get(), txtLen + 1, obj.Get(), 1) != txtLen) {
        return {OPENSSL_ERROR(), {}};
    }

    // Return remaining data.
    auto           offset = static_cast<size_t>(p - data.Get());
    Array<uint8_t> remaining(data.Get() + offset, data.Size() - offset);

    return {ErrorEnum::eNone, remaining};
}

/**
 * AlgorithmIdentifier  ::=  SEQUENCE  {
 *      algorithm               OBJECT IDENTIFIER,
 *      parameters              ANY DEFINED BY algorithm OPTIONAL
 * }
 *
 * This structure consists of:
 * - algorithm: an OBJECT IDENTIFIER identifying the algorithm
 * - parameters: optional ASN.1 data specific to the algorithm (can be absent)
 */
asn1::ASN1ParseResult OpenSSLCryptoProvider::ReadAID(
    const Array<uint8_t>& data, const asn1::ASN1ParseOptions& opt, asn1::AlgorithmIdentifier& aid)
{
    if (opt.mOptional && data.IsEmpty()) {
        aid = {};

        return {ErrorEnum::eNotFound, data};
    }

    struct AIDReader : asn1::ASN1ReaderItf {
        asn1::AlgorithmIdentifier& aid;
        OpenSSLCryptoProvider&     provider;

        AIDReader(asn1::AlgorithmIdentifier& a, OpenSSLCryptoProvider& p)
            : aid(a)
            , provider(p)
        {
        }

        Error OnASN1Element(const asn1::ASN1Value& value) override
        {
            if (value.mTagClass != V_ASN1_UNIVERSAL || value.mTagNumber != V_ASN1_SEQUENCE || !value.mIsConstructed) {
                return AOS_ERROR_WRAP(ErrorEnum::eInvalidArgument);
            }

            // Parse OID
            auto [oidErr, oidRemaining] = provider.ReadOID(value.mValue, {}, aid.mOID);
            if (!oidErr.IsNone()) {
                return oidErr;
            }

            if (!oidRemaining.IsEmpty()) {
                // Parse raw value for parameters including tag+length+value
                asn1::ASN1Value paramsVal;

                auto [rawErr, paramsRem] = provider.ReadRawValue(oidRemaining, {}, paramsVal);
                if (!rawErr.IsNone()) {
                    return rawErr;
                }

                if (!paramsRem.IsEmpty()) {
                    return AOS_ERROR_WRAP(Error(ErrorEnum::eInvalidArgument, "AID params parsing error"));
                }

                aid.mParams.mTagClass  = paramsVal.mTagClass;
                aid.mParams.mTagNumber = paramsVal.mTagNumber;
                aid.mParams.mValue.Rebind(paramsVal.mValue);
            } else {
                // No params present
                aid.mParams = {};
            }

            return ErrorEnum::eNone;
        }
    };

    AIDReader reader(aid, *this);

    asn1::ASN1ParseOptions seqOpt;
    seqOpt.mTag = V_ASN1_SEQUENCE;

    return ReadStruct(data, seqOpt, reader);
}

asn1::ASN1ParseResult OpenSSLCryptoProvider::ReadOctetString(
    const Array<uint8_t>& data, const asn1::ASN1ParseOptions& opt, Array<uint8_t>& result)
{
    if (opt.mOptional && data.IsEmpty()) {
        result = {};

        return {ErrorEnum::eNotFound, data};
    }

    const uint8_t* p   = data.Get();
    auto           len = static_cast<int64_t>(data.Size());

    auto octetStr = DeferRelease(d2i_ASN1_OCTET_STRING(nullptr, &p, len), ASN1_OCTET_STRING_free);
    if (!octetStr) {
        if (opt.mOptional) {
            result = {};

            return {ErrorEnum::eNotFound, data};
        } else {
            return {OPENSSL_ERROR(), {}};
        }
    }

    const uint8_t* dataPtr = ASN1_STRING_get0_data(octetStr.Get());
    int32_t        dataLen = ASN1_STRING_length(octetStr.Get());
    if (dataLen < 0) {
        return {OPENSSL_ERROR(), {}};
    }

    if (auto err = result.Resize(static_cast<size_t>(dataLen)); !err.IsNone()) {
        return {AOS_ERROR_WRAP(err), {}};
    }

    (void)memcpy(result.Get(), dataPtr, static_cast<size_t>(dataLen));

    // Return remaining data.
    auto           offset = static_cast<size_t>(p - data.Get());
    Array<uint8_t> remaining(data.Get() + offset, data.Size() - offset);

    return {ErrorEnum::eNone, remaining};
}

asn1::ASN1ParseResult OpenSSLCryptoProvider::ReadRawValue(
    const Array<uint8_t>& data, const asn1::ASN1ParseOptions& opt, asn1::ASN1Value& result)
{
    if (opt.mOptional && data.IsEmpty()) {
        result = {};

        return {ErrorEnum::eNotFound, data};
    }

    const uint8_t* p      = data.Get();
    int64_t        length = 0;
    int32_t        tag    = 0;
    int32_t        xclass = 0;

    if (auto ret = ASN1_get_object(&p, &length, &tag, &xclass, data.Size());
        (ret & 0x80) != 0) { // cASN1GetObjectError = 0x80
        return {ErrorEnum::eFailed, {}};
    }

    if (length < 0) {
        return {OPENSSL_ERROR(), {}};
    }

    if (opt.mTag.HasValue() && opt.mTag.GetValue() != tag) {
        return {ErrorEnum::eNotFound, {}};
    }

    // Calculate offset to content start
    auto offset = static_cast<size_t>(p - data.Get());

    if (data.Size() < length + offset) {
        return {AOS_ERROR_WRAP(Error(ErrorEnum::eFailed, "insufficient data size for ASN.1 content")), {}};
    }

    result.mTagClass  = xclass;
    result.mTagNumber = tag;
    result.mValue.Rebind(Array<uint8_t>(p, static_cast<size_t>(length)));

    // Return remaining data.
    Array<uint8_t> remaining(data.Get() + length + offset, data.Size() - length - offset);

    return {ErrorEnum::eNone, remaining};
}

/***********************************************************************************************************************
 * Private
 **********************************************************************************************************************/

Error OpenSSLCryptoProvider::OpenSSLHash::Init(OSSL_LIB_CTX* libCtx, const char* mdtype)
{
    mType = EVP_MD_fetch(libCtx, mdtype, nullptr);
    if (!mType) {
        return OPENSSL_ERROR();
    }

    mMDCtx = EVP_MD_CTX_new();
    if (!mMDCtx) {
        EVP_MD_free(mType);
        mType = nullptr;

        return OPENSSL_ERROR();
    }

    if (EVP_DigestInit_ex(mMDCtx, mType, nullptr) != 1) {
        EVP_MD_CTX_free(mMDCtx);
        EVP_MD_free(mType);
        mMDCtx = nullptr;
        mType  = nullptr;

        return OPENSSL_ERROR();
    }

    return ErrorEnum::eNone;
}

Error OpenSSLCryptoProvider::OpenSSLHash::Update(const Array<uint8_t>& data)
{
    if (!mMDCtx) {
        return AOS_ERROR_WRAP(ErrorEnum::eWrongState);
    }

    if (EVP_DigestUpdate(mMDCtx, data.Get(), data.Size()) != 1) {
        return OPENSSL_ERROR();
    }

    return ErrorEnum::eNone;
}

Error OpenSSLCryptoProvider::OpenSSLHash::Finalize(Array<uint8_t>& hash)
{
    if (!mMDCtx || !mType) {
        return AOS_ERROR_WRAP(ErrorEnum::eWrongState);
    }

    if (auto err = hash.Resize(EVP_MD_size(mType)); !err.IsNone()) {
        return err;
    }

    auto size = static_cast<uint32_t>(hash.Size());
    if (EVP_DigestFinal_ex(mMDCtx, hash.Get(), &size) != 1) {
        return OPENSSL_ERROR();
    }

    EVP_MD_free(mType);
    mType = nullptr;

    EVP_MD_CTX_free(mMDCtx);
    mMDCtx = nullptr;

    if (auto err = hash.Resize(size); !err.IsNone()) {
        return err;
    }

    return ErrorEnum::eNone;
}

OpenSSLCryptoProvider::OpenSSLHash::~OpenSSLHash()
{
    if (mType) {
        EVP_MD_free(mType);
    }

    if (mMDCtx) {
        EVP_MD_CTX_free(mMDCtx);
    }
}

/***********************************************************************************************************************
 * OpenSSLAESCipher: common streaming
 **********************************************************************************************************************/

Error OpenSSLCryptoProvider::OpenSSLAESCipher::Init(
    OSSL_LIB_CTX* libCtx, const Array<uint8_t>& key, const Array<uint8_t>& iv, bool encrypt)
{
    if (iv.Size() != GetIVSize()) {
        return AOS_ERROR_WRAP(ErrorEnum::eInvalidArgument);
    }

    if (key.Size() != 16 && key.Size() != 24 && key.Size() != 32) {
        return AOS_ERROR_WRAP(ErrorEnum::eInvalidArgument);
    }

    StaticString<sizeof("AES-256-GCM")> cipherName;

    (void)cipherName.Format("AES-%d-%s", static_cast<int32_t>(key.Size() * 8), GetModeName());

    mCipherType = EVP_CIPHER_fetch(libCtx, cipherName.CStr(), nullptr);
    mCipherCtx  = EVP_CIPHER_CTX_new();
    mEncrypt    = encrypt;

    if (!mCipherType || !mCipherCtx
        || EVP_CipherInit_ex(mCipherCtx, mCipherType, nullptr, key.Get(), iv.Get(), encrypt ? 1 : 0) != 1) {
        auto err = GetOpenSSLError();

        Release();

        return err;
    }

    return ErrorEnum::eNone;
}

Error OpenSSLCryptoProvider::OpenSSLAESCipher::CheckDecryptInput(const Array<uint8_t>& input) const
{
    (void)input;

    return ErrorEnum::eNone;
}

Error OpenSSLCryptoProvider::OpenSSLAESCipher::OnEncryptFinalized()
{
    return ErrorEnum::eNone;
}

Error OpenSSLCryptoProvider::OpenSSLAESCipher::EncryptBlock(const Array<uint8_t>& input, Array<uint8_t>& output)
{
    if (!mCipherCtx || !mEncrypt) {
        return AOS_ERROR_WRAP(ErrorEnum::eWrongState);
    }

    if (input.IsEmpty()) {
        return AOS_ERROR_WRAP(ErrorEnum::eInvalidArgument);
    }

    return Update(input, output);
}

Error OpenSSLCryptoProvider::OpenSSLAESCipher::DecryptBlock(const Array<uint8_t>& input, Array<uint8_t>& output)
{
    if (!mCipherCtx || mEncrypt) {
        return AOS_ERROR_WRAP(ErrorEnum::eWrongState);
    }

    if (auto err = CheckDecryptInput(input); !err.IsNone()) {
        return err;
    }

    return Update(input, output);
}

Error OpenSSLCryptoProvider::OpenSSLAESCipher::Update(const Array<uint8_t>& input, Array<uint8_t>& output)
{
    (void)output.Resize(output.MaxSize());

    int32_t outLen = 0;

    if (EVP_CipherUpdate(mCipherCtx, output.Get(), &outLen, input.Get(), static_cast<int32_t>(input.Size())) != 1) {
        return GetOpenSSLError();
    }

    (void)output.Resize(outLen);

    return ErrorEnum::eNone;
}

Error OpenSSLCryptoProvider::OpenSSLAESCipher::Finalize(Array<uint8_t>& output)
{
    if (!mCipherCtx) {
        return AOS_ERROR_WRAP(ErrorEnum::eWrongState);
    }

    (void)output.Resize(output.MaxSize());

    int32_t outLen = 0;

    auto err = EVP_CipherFinal_ex(mCipherCtx, output.Get(), &outLen) == 1 ? Error(ErrorEnum::eNone) : GetOpenSSLError();

    if (err.IsNone()) {
        (void)output.Resize(outLen);

        err = mEncrypt ? OnEncryptFinalized() : Error(ErrorEnum::eNone);
    }

    // the cipher can't be used after it is finalized, even if the finalization failed (e.g. authentication)
    Release();

    return err;
}

void OpenSSLCryptoProvider::OpenSSLAESCipher::Release()
{
    EVP_CIPHER_CTX_free(mCipherCtx);
    mCipherCtx = nullptr;

    EVP_CIPHER_free(mCipherType);
    mCipherType = nullptr;
}

OpenSSLCryptoProvider::OpenSSLAESCipher::~OpenSSLAESCipher()
{
    Release();
}

/***********************************************************************************************************************
 * OpenSSLAESCBCCipher
 **********************************************************************************************************************/

Error OpenSSLCryptoProvider::OpenSSLAESCBCCipher::CheckDecryptInput(const Array<uint8_t>& input) const
{
    if ((input.Size() % AESCipherItf::cBlockSize) != 0) {
        return AOS_ERROR_WRAP(ErrorEnum::eInvalidArgument);
    }

    return ErrorEnum::eNone;
}

/***********************************************************************************************************************
 * OpenSSLAESGCMCipher
 **********************************************************************************************************************/

Error OpenSSLCryptoProvider::OpenSSLAESGCMCipher::SetTag(const Array<uint8_t>& tag)
{
    if (!GetContext() || IsEncrypt()) {
        return AOS_ERROR_WRAP(ErrorEnum::eWrongState);
    }

    if (tag.Size() != AESCipherItf::cGCMTagSize) {
        return AOS_ERROR_WRAP(ErrorEnum::eInvalidArgument);
    }

    // the tag is passed as a mutable buffer
    mTag = tag;

    if (EVP_CIPHER_CTX_ctrl(GetContext(), EVP_CTRL_AEAD_SET_TAG, static_cast<int32_t>(mTag.Size()), mTag.Get()) != 1) {
        return GetOpenSSLError();
    }

    return ErrorEnum::eNone;
}

Error OpenSSLCryptoProvider::OpenSSLAESGCMCipher::GetTag(Array<uint8_t>& tag)
{
    if (!IsEncrypt() || !mTagReady) {
        return AOS_ERROR_WRAP(ErrorEnum::eWrongState);
    }

    return tag.Assign(mTag);
}

Error OpenSSLCryptoProvider::OpenSSLAESGCMCipher::OnEncryptFinalized()
{
    (void)mTag.Resize(AESCipherItf::cGCMTagSize);

    if (EVP_CIPHER_CTX_ctrl(GetContext(), EVP_CTRL_AEAD_GET_TAG, static_cast<int32_t>(mTag.Size()), mTag.Get()) != 1) {
        return GetOpenSSLError();
    }

    mTagReady = true;

    return ErrorEnum::eNone;
}

Error OpenSSLCryptoProvider::OpenSSLRSAPrivKey::Init(EVP_PKEY* pkey)
{
    mPrivKey = pkey;

    return ErrorEnum::eNone;
}

const PublicKeyItf& OpenSSLCryptoProvider::OpenSSLRSAPrivKey::GetPublic() const
{
    // not implemented
    assert(false);

    return *static_cast<PublicKeyItf*>(nullptr);
}

Error OpenSSLCryptoProvider::OpenSSLRSAPrivKey::Sign(
    const Array<uint8_t>& digest, const SignOptions& options, Array<uint8_t>& signature) const
{
    (void)digest;
    (void)options;
    (void)signature;

    return AOS_ERROR_WRAP(ErrorEnum::eNotSupported);
}

Error OpenSSLCryptoProvider::OpenSSLRSAPrivKey::Decrypt(
    const Array<uint8_t>& cipher, const DecryptionOptions& options, Array<uint8_t>& result) const
{
    if (!mPrivKey) {
        return ErrorEnum::eWrongState;
    }

    struct Decoder : StaticVisitor<Error> {
        Decoder(EVP_PKEY* pkey, const Array<uint8_t>& cipher, Array<uint8_t>& result)
            : mPrivKey(pkey)
            , mCipher(cipher)
            , mResult(result)
        {
        }

        Error Visit(const PKCS1v15DecryptionOptions& opts) const
        {
            if (opts.mKeySize != 0) {
                return AOS_ERROR_WRAP(ErrorEnum::eNotSupported);
            }

            auto ctx = DeferRelease(EVP_PKEY_CTX_new(mPrivKey, nullptr), EVP_PKEY_CTX_free);
            if (!ctx) {
                return OPENSSL_ERROR();
            }

            if (EVP_PKEY_decrypt_init(ctx.Get()) <= 0) {
                return OPENSSL_ERROR();
            }

            if (EVP_PKEY_CTX_set_rsa_padding(ctx.Get(), RSA_PKCS1_PADDING) <= 0) {
                return OPENSSL_ERROR();
            }

            (void)mResult.Resize(mResult.MaxSize());

            size_t outLen = mResult.MaxSize();
            if (EVP_PKEY_decrypt(ctx.Get(), mResult.Get(), &outLen, mCipher.Get(), mCipher.Size()) <= 0) {
                return OPENSSL_ERROR();
            }

            (void)mResult.Resize(outLen);

            return ErrorEnum::eNone;
        }

        Error Visit(const OAEPDecryptionOptions& opts) const
        {
            auto nid = openssl::ConvertHashAlgToNID(opts.mHash);
            if (nid == NID_undef) {
                return AOS_ERROR_WRAP(ErrorEnum::eNotSupported);
            }

            const EVP_MD* md = EVP_get_digestbynid(nid);
            if (!md) {
                return OPENSSL_ERROR();
            }

            auto ctx = DeferRelease(EVP_PKEY_CTX_new(mPrivKey, nullptr), EVP_PKEY_CTX_free);
            if (!ctx) {
                return OPENSSL_ERROR();
            }

            if (EVP_PKEY_decrypt_init(ctx.Get()) <= 0) {
                return OPENSSL_ERROR();
            }

            if (EVP_PKEY_CTX_set_rsa_padding(ctx.Get(), RSA_PKCS1_OAEP_PADDING) <= 0) {
                return OPENSSL_ERROR();
            }

            if (EVP_PKEY_CTX_set_rsa_oaep_md(ctx.Get(), md) <= 0) {
                return OPENSSL_ERROR();
            }

            (void)mResult.Resize(mResult.MaxSize());

            size_t outLen = mResult.Size();
            if (EVP_PKEY_decrypt(ctx.Get(), mResult.Get(), &outLen, mCipher.Get(), mCipher.Size()) <= 0) {
                return OPENSSL_ERROR();
            }

            (void)mResult.Resize(outLen);

            return ErrorEnum::eNone;
        }

    private:
        EVP_PKEY*             mPrivKey = nullptr;
        const Array<uint8_t>& mCipher;
        Array<uint8_t>&       mResult;
    };

    return options.ApplyVisitor(Decoder {mPrivKey, cipher, result});
}

OpenSSLCryptoProvider::OpenSSLRSAPrivKey::~OpenSSLRSAPrivKey()
{
    if (mPrivKey) {
        EVP_PKEY_free(mPrivKey);
        mPrivKey = nullptr;
    }
}

} // namespace aos::crypto
