/*
 * Copyright (C) 2024 Renesas Electronics Corporation.
 * Copyright (C) 2024 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#if defined(__ZEPHYR__)
#include <zephyr/sys/timeutil.h>
#else
#include <time.h>
#endif

#include <mbedtls/asn1.h>
#include <mbedtls/asn1write.h>
#include <mbedtls/md.h>
#include <mbedtls/oid.h>
#include <mbedtls/pem.h>
#include <mbedtls/pk.h>
#include <mbedtls/platform.h>
#include <mbedtls/psa_util.h>
#include <mbedtls/rsa.h>
#include <mbedtls/sha1.h>
#include <mbedtls/sha512.h>
#include <mbedtls/x509.h>
#include <psa/crypto.h>

#include <core/common/tools/logger.hpp>

#include "cryptoprovider.hpp"

extern "C" {
// The following functions became private in mbedtls since 3.6.0.
// As a workaround declare them below.
int mbedtls_x509_get_name(uint8_t** p, const uint8_t* end, mbedtls_x509_name* cur); // NOSONAR cpp:M23_058
int mbedtls_x509_write_names(uint8_t** p, uint8_t* start, mbedtls_asn1_named_data* first); // NOSONAR cpp:M23_058
}

namespace aos::crypto {

/***********************************************************************************************************************
 * Consts
 **********************************************************************************************************************/

static constexpr auto cMbedTLSASN1Universal = 0;

/***********************************************************************************************************************
 * Static
 **********************************************************************************************************************/

static int32_t ASN1EncodeDERSequence(const Array<Array<uint8_t>>& items, uint8_t** p, const uint8_t* start)
{
    size_t                   len = 0;
    [[maybe_unused]] int32_t ret = 0;

    for (int32_t i = static_cast<int32_t>(items.Size()) - 1; i >= 0; i--) {
        const auto& item = items[i];
        MBEDTLS_ASN1_CHK_ADD(len, mbedtls_asn1_write_raw_buffer(p, start, item.Get(), item.Size()));
    }

    MBEDTLS_ASN1_CHK_ADD(len, mbedtls_asn1_write_len(p, start, len));
    MBEDTLS_ASN1_CHK_ADD(len, mbedtls_asn1_write_tag(p, start, MBEDTLS_ASN1_SEQUENCE | MBEDTLS_ASN1_CONSTRUCTED));

    return static_cast<int32_t>(len);
}

static int32_t ASN1EncodeObjectIds(const Array<asn1::ObjectIdentifier>& oids, uint8_t** p, const uint8_t* start)
{
    size_t len = 0;

    for (int32_t i = static_cast<int32_t>(oids.Size()) - 1; i >= 0; i--) {
        const auto& oid = oids[i];

        mbedtls_asn1_buf resOID = {};

        if (auto oidRet = mbedtls_oid_from_numeric_string(&resOID, oid.Get(), oid.Size()); oidRet != 0) {
            return oidRet;
        }

        auto writeRet = mbedtls_asn1_write_oid(p, start, reinterpret_cast<const char*>(resOID.p), resOID.len);
        mbedtls_free(resOID.p);

        if (writeRet < 0) {
            return writeRet;
        }

        len += writeRet;
    }

    [[maybe_unused]] int32_t ret = 0;

    MBEDTLS_ASN1_CHK_ADD(len, mbedtls_asn1_write_len(p, start, len));
    MBEDTLS_ASN1_CHK_ADD(len, mbedtls_asn1_write_tag(p, start, MBEDTLS_ASN1_SEQUENCE | MBEDTLS_ASN1_CONSTRUCTED));

    return static_cast<int32_t>(len);
}

static int32_t ASN1EncodeBigInt(const Array<uint8_t>& number, uint8_t** p, const uint8_t* start)
{
    size_t                   len = 0;
    [[maybe_unused]] int32_t ret = 0;

    // Implementation currently uses a little endian integer format to make ECDSA::Sign(PKCS11)/Verify(mbedtls)
    // combination work.
    MBEDTLS_ASN1_CHK_ADD(len, mbedtls_asn1_write_raw_buffer(p, start, number.Get(), number.Size()));

    MBEDTLS_ASN1_CHK_ADD(len, mbedtls_asn1_write_len(p, start, len));
    MBEDTLS_ASN1_CHK_ADD(len, mbedtls_asn1_write_tag(p, start, MBEDTLS_ASN1_INTEGER));

    return static_cast<int32_t>(len);
}

static Error ASN1RemoveTag(const Array<uint8_t>& src, Array<uint8_t>& dst, int32_t tag)
{
    auto*  p   = const_cast<uint8_t*>(src.Get()); // NOSONAR cpp:M23_090
    size_t len = 0;

    if (auto ret = mbedtls_asn1_get_tag(&p, src.end(), &len, tag); ret < 0) {
        return ret;
    }

    if (auto tagAndLenSize = p - src.Get(); src.Size() - tagAndLenSize != len) {
        return ErrorEnum::eInvalidArgument;
    }

    if (auto err = dst.Resize(len); !err.IsNone()) {
        return err;
    }

    (void)memmove(dst.Get(), p, len);

    return ErrorEnum::eNone;
}

static Error ParseDN(const mbedtls_x509_name& dn, String& result)
{
    (void)result.Resize(result.MaxSize());

    auto ret = mbedtls_x509_dn_gets(result.Get(), result.Size(), &dn);
    if (ret <= 0) {
        return AOS_ERROR_WRAP(ret);
    }

    (void)result.Resize(ret);

    return ErrorEnum::eNone;
}

static int SeedDRBG(mbedtls_ctr_drbg_context& ctrDrbg, mbedtls_entropy_context& entropy)
{
    constexpr char cPers[] = "test";

    return mbedtls_ctr_drbg_seed(
        &ctrDrbg, mbedtls_entropy_func, &entropy, reinterpret_cast<const uint8_t*>(cPers), sizeof(cPers) - 1);
}

static Error ParsePrivateKey(const String& pemCAKey, mbedtls_pk_context& privKey)
{
    mbedtls_ctr_drbg_context ctrDrbg;
    mbedtls_entropy_context  entropy;

    mbedtls_ctr_drbg_init(&ctrDrbg);
    [[maybe_unused]] auto freeDRBG = DeferRelease(&ctrDrbg, mbedtls_ctr_drbg_free);

    mbedtls_entropy_init(&entropy);
    [[maybe_unused]] auto freeEntropy = DeferRelease(&entropy, mbedtls_entropy_free);

    if (auto ret = SeedDRBG(ctrDrbg, entropy); ret != 0) {
        return AOS_ERROR_WRAP(ret);
    }

    if (auto ret = mbedtls_pk_parse_key(&privKey, reinterpret_cast<const uint8_t*>(pemCAKey.Get()), pemCAKey.Size() + 1,
            nullptr, 0, mbedtls_ctr_drbg_random, &ctrDrbg);
        ret != 0) {
        return AOS_ERROR_WRAP(ret);
    }

    return ErrorEnum::eNone;
}

// Implementation is based on https://github.com/Mbed-TLS/mbedtls/blob/development/programs/x509/cert_write.c
static Error CreateClientCert(const mbedtls_x509_csr& csr, const mbedtls_pk_context& caKey,
    const mbedtls_x509_crt& caCert, const Array<uint8_t>& serial, String& pemClientCert)
{
    mbedtls_x509write_cert clientCert;

    mbedtls_x509write_crt_init(&clientCert);
    [[maybe_unused]] auto freeCrt = DeferRelease(&clientCert, mbedtls_x509write_crt_free);

    mbedtls_x509write_crt_set_md_alg(&clientCert, MBEDTLS_MD_SHA256);

    // set CSR properties
    StaticString<crypto::cCertSubjSize> subject;

    if (auto err = ParseDN(csr.subject, subject); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto ret = mbedtls_x509write_crt_set_subject_name(&clientCert, subject.Get()); ret != 0) {
        return AOS_ERROR_WRAP(ret);
    }

    mbedtls_x509write_crt_set_subject_key(&clientCert, const_cast<mbedtls_pk_context*>(&csr.pk)); // NOSONAR cpp:M23_090

    // set CA certificate properties
    StaticString<crypto::cCertIssuerSize> issuer;

    if (auto err = ParseDN(caCert.subject, issuer); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto ret = mbedtls_x509write_crt_set_issuer_name(&clientCert, issuer.Get()); ret != 0) {
        return AOS_ERROR_WRAP(ret);
    }

    // set CA key
    mbedtls_x509write_crt_set_issuer_key(&clientCert, const_cast<mbedtls_pk_context*>(&caKey)); // NOSONAR cpp:M23_090

    // set additional properties: serial, valid time interval
    if (auto ret = mbedtls_x509write_crt_set_serial_raw(
            &clientCert, const_cast<uint8_t*>(serial.Get()), serial.Size()); // NOSONAR cpp:M23_090
        ret != 0) {
        return AOS_ERROR_WRAP(ret);
    }

    StaticString<cTimeStrLen> notBefore;
    StaticString<cTimeStrLen> notAfter;

    Error err;

    Tie(notBefore, err) = asn1::ConvertTimeToASN1Str(Time::Now());
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    Tie(notAfter, err) = asn1::ConvertTimeToASN1Str(Time::Now().Add(Years(1)));
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    // MbedTLS does not support UTC time format
    (void)notBefore.RightTrim("Z");
    (void)notAfter.RightTrim("Z");

    if (auto ret = mbedtls_x509write_crt_set_validity(&clientCert, notBefore.CStr(), notAfter.CStr()); ret != 0) {
        return AOS_ERROR_WRAP(ret);
    }

    // write client certificate to the buffer
    (void)pemClientCert.Resize(pemClientCert.MaxSize());

    if (auto ret = mbedtls_x509write_crt_pem(&clientCert, reinterpret_cast<uint8_t*>(pemClientCert.Get()),
            pemClientCert.Size() + 1, mbedtls_ctr_drbg_random, nullptr);
        ret != 0) {
        return AOS_ERROR_WRAP(ret);
    }

    (void)pemClientCert.Resize(strnlen(pemClientCert.Get(), pemClientCert.MaxSize()));

    return aos::ErrorEnum::eNone;
}

Error GetASN1Object(
    const uint8_t** pp, int64_t& length, int32_t& tag, int32_t& xclass, bool& isConstructed, int64_t size)
{
    if (pp == nullptr || *pp == nullptr || size <= 0) {
        return AOS_ERROR_WRAP(ErrorEnum::eInvalidArgument);
    }

    const uint8_t* p   = *pp;
    const uint8_t* end = p + size;

    // Extract class, constructed bit, and tag number.
    uint8_t firstByte = *p;
    xclass            = firstByte & MBEDTLS_ASN1_TAG_CLASS_MASK;
    isConstructed     = (firstByte & MBEDTLS_ASN1_CONSTRUCTED) != 0;
    int32_t tagNumber = firstByte & MBEDTLS_ASN1_TAG_VALUE_MASK;
    p++;

    // Handle long-form tag.
    static constexpr auto cLongTag     = 0x1F;
    static constexpr auto cLongTagMask = 0x7F;

    if (tagNumber == cLongTag) {
        tagNumber = 0;
        uint8_t b = 0;
        do {
            if (p >= end) {
                return AOS_ERROR_WRAP(ErrorEnum::eInvalidArgument);
            }

            b         = *p++;
            tagNumber = (tagNumber << 7) | (b & cLongTagMask);
        } while (b & 0x80); // MSB == 1 => continue.
    }

    tag = tagNumber;

    // Read length.
    size_t len = 0;
    if (auto ret = mbedtls_asn1_get_len(const_cast<uint8_t**>(&p), end, &len); ret != 0) { // NOSONAR cpp:M23_090
        return AOS_ERROR_WRAP(ErrorEnum::eFailed);
    }

    length = static_cast<int64_t>(len);

    // Set pointer to start of content.
    *pp = p;

    return ErrorEnum::eNone;
}

static asn1::ASN1ParseResult ContainerNotFoundOrError(
    const Array<uint8_t>& data, const asn1::ASN1ParseOptions& opt, const Error& err)
{
    if (opt.mOptional) {
        return {AOS_ERROR_WRAP(ErrorEnum::eNotFound), data};
    }

    return {err, {}};
}

static Error ValidateContainerTag(
    const asn1::ASN1ParseOptions& opt, int32_t tag, int32_t xclass, int32_t expectedUniversalTag)
{
    if (opt.mTag.HasValue()) {
        if (opt.mTag.GetValue() != tag) {
            return AOS_ERROR_WRAP(Error(ErrorEnum::eFailed, "tag doesn't match"));
        }

        return ErrorEnum::eNone;
    }

    if (!(xclass == cMbedTLSASN1Universal && tag == expectedUniversalTag)) {
        return AOS_ERROR_WRAP(Error(ErrorEnum::eFailed, "bad tag for container"));
    }

    return ErrorEnum::eNone;
}

static Error ReadContainerElements(const uint8_t* elemPtr, size_t bytesLeft, asn1::ASN1ReaderItf& asn1reader)
{
    while (bytesLeft > 0) {
        int64_t elemLength    = 0;
        int32_t elemTag       = 0;
        int32_t elemClass     = 0;
        bool    isConstructed = false;

        const uint8_t* nextPtr = elemPtr;
        if (auto err
            = GetASN1Object(&nextPtr, elemLength, elemTag, elemClass, isConstructed, static_cast<int64_t>(bytesLeft));
            !err.IsNone()) {
            return AOS_ERROR_WRAP(Error(ErrorEnum::eFailed, "failed to parse element"));
        }

        // Element content
        Array<uint8_t> elemContent(elemPtr + (nextPtr - elemPtr), static_cast<size_t>(elemLength));
        bool           elemConstructed = (elemTag & MBEDTLS_ASN1_CONSTRUCTED) != 0;

        // Pass element to ASN1Reader
        if (auto e = asn1reader.OnASN1Element(asn1::ASN1Value {elemClass, elemTag, elemConstructed, elemContent});
            !e.IsNone()) {
            return e;
        }

        // Advance pointer
        size_t totalElemSize = static_cast<size_t>(nextPtr - elemPtr) + static_cast<size_t>(elemLength);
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
    int32_t              expectedUniversalTag) // MBEDTLS_ASN1_SEQUENCE or MBEDTLS_ASN1_SET
{
    if (opt.mOptional && data.IsEmpty()) {
        return {ErrorEnum::eNone, {}};
    }

    const uint8_t* p = data.Get();

    int64_t length        = 0;
    int32_t tag           = 0;
    int32_t xclass        = 0;
    bool    isConstructed = false;

    // Parse ASN.1 header: tag + length, pointer moves to content start
    if (auto err = GetASN1Object(&p, length, tag, xclass, isConstructed, data.Size()); !err.IsNone()) {
        return ContainerNotFoundOrError(data, opt, err);
    }

    // Validate tag if specified, otherwise accept expectedUniversalTag
    if (auto err = ValidateContainerTag(opt, tag, xclass, expectedUniversalTag); !err.IsNone()) {
        return ContainerNotFoundOrError(data, opt, err);
    }

    if (!isConstructed) {
        return {AOS_ERROR_WRAP(Error(ErrorEnum::eFailed, "expected constructed ASN.1 element")), {}};
    }

    // Verify sufficient data
    auto offset = static_cast<size_t>(p - data.Get());
    if (data.Size() < length + offset) {
        return {AOS_ERROR_WRAP(Error(ErrorEnum::eFailed, "insufficient data size for ASN.1 content")), {}};
    }

    // Iterate over the elements inside the container
    if (auto err = ReadContainerElements(p, static_cast<size_t>(length), asn1reader); !err.IsNone()) {
        return {err, {}};
    }

    // Remaining data
    auto remaining = Array<uint8_t>(data.Get() + offset + length, data.Size() - offset - length);

    return {ErrorEnum::eNone, remaining};
}

Error VerifyRSASignature(const RSAPublicKey& pubKey, mbedtls_md_type_t hash, const x509::Padding& padding,
    const Array<uint8_t>& digest, const Array<uint8_t>& signature)
{
    mbedtls_rsa_context rsa;
    mbedtls_rsa_init(&rsa);
    [[maybe_unused]] auto releaseRSA = DeferRelease(&rsa, mbedtls_rsa_free);

    auto ret = mbedtls_rsa_import_raw(&rsa, pubKey.GetN().Get(), pubKey.GetN().Size(), nullptr, 0, // P - unused
        nullptr, 0, // Q - unused
        nullptr, 0, // D - unused
        pubKey.GetE().Get(), pubKey.GetE().Size());
    if (ret != 0) {
        return AOS_ERROR_WRAP(ret);
    }

    ret = mbedtls_rsa_complete(&rsa);
    if (ret != 0) {
        return AOS_ERROR_WRAP(ret);
    }

    // Choose padding mode
    if (padding == x509::PaddingEnum::ePKCS1v1_5) {
        ret = mbedtls_rsa_set_padding(&rsa, MBEDTLS_RSA_PKCS_V15, hash);
        if (ret != 0) {
            return AOS_ERROR_WRAP(ret);
        }

        ret = mbedtls_rsa_rsassa_pkcs1_v15_verify(&rsa, hash,
            static_cast<unsigned int>(digest.Size()), // NOSONAR cpp:M23_058
            digest.Get(), signature.Get());
    } else if (padding == x509::PaddingEnum::ePSS) {
        ret = mbedtls_rsa_set_padding(&rsa, MBEDTLS_RSA_PKCS_V21, hash);
        if (ret != 0) {
            return AOS_ERROR_WRAP(ret);
        }

        ret = mbedtls_rsa_rsassa_pss_verify(&rsa, hash, static_cast<unsigned int>(digest.Size()), // NOSONAR cpp:M23_058
            digest.Get(), signature.Get());
    } else {
        return AOS_ERROR_WRAP(Error(ErrorEnum::eNotSupported, "not supported padding"));
    }

    if (ret != 0) {
        return AOS_ERROR_WRAP(ret);
    }

    return ErrorEnum::eNone;
}

mbedtls_md_type_t ConvertToMD(const Hash& hash)
{
    switch (hash.GetValue()) {
    case HashEnum::eSHA1:
        return MBEDTLS_MD_SHA1;

    case HashEnum::eSHA224:
        return MBEDTLS_MD_SHA224;

    case HashEnum::eSHA256:
        return MBEDTLS_MD_SHA256;

    case HashEnum::eSHA384:
        return MBEDTLS_MD_SHA384;

    case HashEnum::eSHA512:
        return MBEDTLS_MD_SHA512;

    case HashEnum::eSHA3_224:
        return MBEDTLS_MD_SHA3_224;

    case HashEnum::eSHA3_256:
        return MBEDTLS_MD_SHA3_256;
    // not supported
    case HashEnum::eSHA512_224:
    case HashEnum::eSHA512_256:
    case HashEnum::eNone:
        return MBEDTLS_MD_NONE;

    default:
        return MBEDTLS_MD_NONE;
    }
}

Error VerifyECDSASignature(const ECDSAPublicKey& pubKey, const Array<uint8_t>& digest, const Array<uint8_t>& signature)
{
    if (digest.IsEmpty() || signature.IsEmpty()) {
        return AOS_ERROR_WRAP(ErrorEnum::eInvalidArgument);
    }

    mbedtls_ecp_group     grp;
    mbedtls_ecp_point     ecPoint;
    mbedtls_ecdsa_context ctx;
    mbedtls_ecp_keypair   keypair;

    mbedtls_ecp_group_init(&grp);
    [[maybe_unused]] auto grpRelease = DeferRelease(&grp, mbedtls_ecp_group_free);

    mbedtls_ecp_point_init(&ecPoint);
    [[maybe_unused]] auto QRelease = DeferRelease(&ecPoint, mbedtls_ecp_point_free);

    mbedtls_ecdsa_init(&ctx);
    [[maybe_unused]] auto ctxRelease = DeferRelease(&ctx, mbedtls_ecdsa_free);

    mbedtls_ecp_keypair_init(&keypair);
    [[maybe_unused]] auto keypairRelease = DeferRelease(&keypair, mbedtls_ecp_keypair_free);

    // Init public key.
    mbedtls_asn1_buf oidBuf;
    oidBuf.p   = const_cast<uint8_t*>(pubKey.GetECParamsOID().Get()); // NOSONAR cpp:M23_090
    oidBuf.len = pubKey.GetECParamsOID().Size();
    oidBuf.tag = MBEDTLS_ASN1_OID;

    mbedtls_ecp_group_id grpID = MBEDTLS_ECP_DP_NONE;
    if (auto ret = mbedtls_oid_get_ec_grp(&oidBuf, &grpID); ret != 0) {
        return AOS_ERROR_WRAP(ret);
    }

    if (auto ret = mbedtls_ecp_group_load(&grp, grpID); ret != 0) {
        return AOS_ERROR_WRAP(ret);
    }

    if (auto ret = mbedtls_ecp_point_read_binary(&grp, &ecPoint, pubKey.GetECPoint().Get(), pubKey.GetECPoint().Size());
        ret != 0) {
        return AOS_ERROR_WRAP(ret);
    }

    if (auto pubRet = mbedtls_ecp_set_public_key(grpID, &keypair, &ecPoint); pubRet != 0) {
        return AOS_ERROR_WRAP(pubRet);
    }

    if (auto keyRet = mbedtls_ecdsa_from_keypair(&ctx, &keypair); keyRet != 0) {
        return AOS_ERROR_WRAP(keyRet);
    }

    // Read signature.
    mbedtls_mpi r;
    mbedtls_mpi s;

    mbedtls_mpi_init(&r);
    [[maybe_unused]] auto releaseR = DeferRelease(&r, mbedtls_mpi_free);

    mbedtls_mpi_init(&s);
    [[maybe_unused]] auto releaseS = DeferRelease(&s, mbedtls_mpi_free);

    size_t rsLen = signature.Size() / 2;

    if (mbedtls_mpi_read_binary(&r, signature.Get(), rsLen) != 0) {
        return AOS_ERROR_WRAP(Error(ErrorEnum::eFailed, "read signature failed"));
    }

    if (mbedtls_mpi_read_binary(&s, signature.Get() + rsLen, rsLen) != 0) {
        return AOS_ERROR_WRAP(Error(ErrorEnum::eFailed, "read signature failed"));
    }

    // Verify signature. Alternative solution - create additional buffer for der signature; convert with
    // mbedtls_ecdsa_raw_to_der; verify with mbedtls_ecdsa_read_signature.
    if (mbedtls_ecdsa_verify(&ctx.private_grp, digest.Get(), digest.Size(), &ctx.private_Q, &r, &s) != 0) {
        return AOS_ERROR_WRAP(Error(ErrorEnum::eFailed, "ECDSA verification failed"));
    }

    return ErrorEnum::eNone;
}

static Error ParseSubjectKeyID(mbedtls_asn1_buf buf, size_t tagLen, x509::Certificate& cert)
{
    uint8_t* p   = buf.p + tagLen;
    size_t   len = 0;

    auto err = mbedtls_asn1_get_tag(&p, p + buf.len - 2 - tagLen, &len, MBEDTLS_ASN1_OCTET_STRING);
    if (err != 0) {
        return AOS_ERROR_WRAP(err);
    }

    err = mbedtls_asn1_get_tag(&p, p + buf.len - 2, &len, MBEDTLS_ASN1_OCTET_STRING);
    if (err != 0) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto resizeErr = cert.mSubjectKeyID.Resize(len); !resizeErr.IsNone()) {
        return AOS_ERROR_WRAP(resizeErr);
    }

    (void)memcpy(cert.mSubjectKeyID.Get(), p, len);

    return ErrorEnum::eNone;
}

static Error ParseAuthorityKeyID(mbedtls_asn1_buf buf, size_t tagLen, x509::Certificate& cert)
{
    uint8_t* p   = buf.p + tagLen;
    size_t   len = 0;

    auto err = mbedtls_asn1_get_tag(&p, buf.p + buf.len, &len, MBEDTLS_ASN1_OCTET_STRING);
    if (err != 0) {
        return AOS_ERROR_WRAP(err);
    }

    if (*p != (MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE)) {
        return AOS_ERROR_WRAP(MBEDTLS_ERR_ASN1_UNEXPECTED_TAG);
    }

    err = mbedtls_asn1_get_tag(&p, buf.p + buf.len, &len, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE);
    if (err != 0) {
        return AOS_ERROR_WRAP(err);
    }

    // cppcheck-suppress badBitmaskCheck
    if (*p != (MBEDTLS_ASN1_CONTEXT_SPECIFIC | 0)) {
        return AOS_ERROR_WRAP(MBEDTLS_ERR_ASN1_UNEXPECTED_TAG);
    }

    // cppcheck-suppress badBitmaskCheck
    err = mbedtls_asn1_get_tag(&p, buf.p + buf.len, &len, MBEDTLS_ASN1_CONTEXT_SPECIFIC | 0);
    if (err != 0) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto resizeErr = cert.mAuthorityKeyID.Resize(len); !resizeErr.IsNone()) {
        return AOS_ERROR_WRAP(resizeErr);
    }

    (void)memcpy(cert.mAuthorityKeyID.Get(), p, len);

    return ErrorEnum::eNone;
}

static Error ParseIssuerGeneralName(uint8_t*& p, const uint8_t* end, x509::Certificate& cert)
{
    size_t gnLen = 0;

    // Parse one GeneralName sequence
    if (auto ret = mbedtls_asn1_get_tag(&p, end, &gnLen, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE); ret != 0) {
        return AOS_ERROR_WRAP(ret);
    }

    const uint8_t* gnEnd = p + gnLen;

    // Parse context-specific tag 6 (GEN_URI)
    if (auto uriRet = mbedtls_asn1_get_tag(&p, gnEnd, &gnLen, MBEDTLS_ASN1_CONTEXT_SPECIFIC | 6); uriRet == 0) {
        StaticString<cURLLen> str;
        if (auto insErr = str.Insert(str.begin(), reinterpret_cast<char*>(p), reinterpret_cast<char*>(p) + gnLen);
            !insErr.IsNone()) {
            return AOS_ERROR_WRAP(insErr);
        }

        if (auto pushErr = cert.mIssuerURLs.PushBack(str); !pushErr.IsNone()) {
            return AOS_ERROR_WRAP(pushErr);
        }
    }

    p += gnLen;

    return ErrorEnum::eNone;
}

static Error ParseIssuerAltName(mbedtls_asn1_buf buf, size_t tagLen, x509::Certificate& cert)
{
    uint8_t* p   = buf.p + tagLen;
    size_t   len = 0;

    // Get OCTET STRING containing the extension value
    if (auto ret = mbedtls_asn1_get_tag(&p, buf.p + buf.len, &len, MBEDTLS_ASN1_OCTET_STRING); ret != 0) {
        return AOS_ERROR_WRAP(ret);
    }

    const uint8_t* end = p + len;

    // Iterate over GeneralNames sequence
    while (p < end) {
        if (auto err = ParseIssuerGeneralName(p, end, cert); !err.IsNone()) {
            return err;
        }
    }

    return ErrorEnum::eNone;
}

static Error ParseX509Extension(mbedtls_asn1_buf buf, size_t tagLen, x509::Certificate& cert)
{
    if (tagLen == MBEDTLS_OID_SIZE(MBEDTLS_OID_SUBJECT_KEY_IDENTIFIER)
        && !memcmp(buf.p, MBEDTLS_OID_SUBJECT_KEY_IDENTIFIER, tagLen)) {
        if (auto err = ParseSubjectKeyID(buf, tagLen, cert); !err.IsNone()) {
            return err;
        }
    }

    if (tagLen == MBEDTLS_OID_SIZE(MBEDTLS_OID_AUTHORITY_KEY_IDENTIFIER)
        && !memcmp(buf.p, MBEDTLS_OID_AUTHORITY_KEY_IDENTIFIER, tagLen)) {
        if (auto err = ParseAuthorityKeyID(buf, tagLen, cert); !err.IsNone()) {
            return err;
        }
    }

    if (tagLen == MBEDTLS_OID_SIZE(MBEDTLS_OID_ISSUER_ALT_NAME)
        && !memcmp(buf.p, MBEDTLS_OID_ISSUER_ALT_NAME, tagLen)) {
        return ParseIssuerAltName(buf, tagLen, cert);
    }

    return ErrorEnum::eNone;
}

/***********************************************************************************************************************
 * Public
 **********************************************************************************************************************/

Error MbedTLSCryptoProvider::Init(AllocatorItf& allocator)
{
    LOG_DBG() << "Init mbedTLS crypto provider";

    mAllocator = &allocator;

    auto ret = psa_crypto_init();

    return ret != PSA_SUCCESS ? AOS_ERROR_WRAP(ret) : ErrorEnum::eNone;
}

Error MbedTLSCryptoProvider::CreateCSR(const x509::CSR& templ, const PrivateKeyItf& privKey, String& pemCSR)
{
    mbedtls_x509write_csr csr;
    mbedtls_pk_context    key;

    LOG_DBG() << "Create CSR";

    InitializeCSR(csr, key);
    auto freeCSR = DeferRelease(&csr, mbedtls_x509write_csr_free);
    auto freeKey = DeferRelease(&key, mbedtls_pk_free);

    auto ret = SetupOpaqueKey(key, privKey);
    if (!ret.mError.IsNone()) {
        return ret.mError;
    }

    auto keyID = ret.mValue.mKeyID;

    auto cleanupPSA = DeferRelease(&keyID, [](const psa_key_id_t* keyPtr) { AosPsaRemoveKey(*keyPtr); });

    mbedtls_x509write_csr_set_md_alg(&csr, ret.mValue.mMDType);

    if (auto err = SetCSRProperties(csr, key, templ); err != ErrorEnum::eNone) {
        return err;
    }

    return WriteCSRPem(csr, pemCSR);
}

Error MbedTLSCryptoProvider::CreateCertificate(
    const x509::Certificate& templ, const x509::Certificate& parent, const PrivateKeyItf& privKey, String& pemCert)
{
    mbedtls_x509write_cert   cert;
    mbedtls_pk_context       pk;
    mbedtls_entropy_context  entropy;
    mbedtls_ctr_drbg_context ctrDrbg;

    LOG_DBG() << "Create certificate";

    auto initErr = InitializeCertificate(cert, pk, ctrDrbg, entropy);

    auto freeCert    = DeferRelease(&cert, mbedtls_x509write_crt_free);
    auto freePK      = DeferRelease(&pk, mbedtls_pk_free);
    auto freeCtrDrbg = DeferRelease(&ctrDrbg, mbedtls_ctr_drbg_free);
    auto freeEntropy = DeferRelease(&entropy, mbedtls_entropy_free);

    if (initErr != ErrorEnum::eNone) {
        return initErr;
    }

    auto ret = SetupOpaqueKey(pk, privKey);
    if (!ret.mError.IsNone()) {
        return ret.mError;
    }

    auto keyID = ret.mValue.mKeyID;

    auto cleanupPSA = DeferRelease(&keyID, [](const psa_key_id_t* keyPtr) { AosPsaRemoveKey(*keyPtr); });

    mbedtls_x509write_crt_set_md_alg(&cert, ret.mValue.mMDType);

    if (auto err = SetCertificateProperties(cert, pk, ctrDrbg, templ, parent); err != ErrorEnum::eNone) {
        return err;
    }

    return WriteCertificatePem(cert, pemCert);
}

Error MbedTLSCryptoProvider::CreateClientCert(const String& pemCSR, const String& pemCAKey, const String& pemCACert,
    const Array<uint8_t>& serial, String& pemClientCert)
{
    mbedtls_x509_csr   csr;
    mbedtls_pk_context caKey;
    mbedtls_x509_crt   caCrt;

    // parse CSR
    mbedtls_x509_csr_init(&csr);
    [[maybe_unused]] auto freeCSR = DeferRelease(&csr, mbedtls_x509_csr_free);

    auto ret = mbedtls_x509_csr_parse(&csr, reinterpret_cast<const uint8_t*>(pemCSR.Get()), pemCSR.Size() + 1);
    if (ret != 0) {
        return AOS_ERROR_WRAP(ret);
    }

    // parse CA key
    mbedtls_pk_init(&caKey);
    [[maybe_unused]] auto freeKey = DeferRelease(&caKey, mbedtls_pk_free);

    if (auto err = ParsePrivateKey(pemCAKey, caKey); !err.IsNone()) {
        return err;
    }

    // parse CA cert
    mbedtls_x509_crt_init(&caCrt);
    [[maybe_unused]] auto freeCRT = DeferRelease(&caCrt, mbedtls_x509_crt_free);

    ret = mbedtls_x509_crt_parse(&caCrt, reinterpret_cast<const uint8_t*>(pemCACert.CStr()), pemCACert.Size() + 1);
    if (ret != 0) {
        return AOS_ERROR_WRAP(ret);
    }

    // create client certificate
    return aos::crypto::CreateClientCert(csr, caKey, caCrt, serial, pemClientCert);
}

Error MbedTLSCryptoProvider::PEMToX509Certs(const String& pemBlob, Array<x509::Certificate>& resultCerts)
{
    mbedtls_x509_crt crt;

    LOG_DBG() << "Convert certs from PEM to x509";

    mbedtls_x509_crt_init(&crt);
    [[maybe_unused]] auto freeCRT = DeferRelease(&crt, mbedtls_x509_crt_free);

    if (auto ret = mbedtls_x509_crt_parse(&crt, reinterpret_cast<const uint8_t*>(pemBlob.CStr()), pemBlob.Size() + 1);
        ret != 0) {
        return AOS_ERROR_WRAP(ret);
    }

    mbedtls_x509_crt* currentCrt = &crt;

    while (currentCrt != nullptr) {
        if (auto err = resultCerts.EmplaceBack(); !err.IsNone()) {
            return err;
        }

        auto& cert = resultCerts.Back();

        if (auto err = ParseX509Certs(currentCrt, cert); !err.IsNone()) {
            return err;
        }

        currentCrt = currentCrt->next;
    }

    return ErrorEnum::eNone;
}

Error MbedTLSCryptoProvider::X509CertToPEM(const x509::Certificate& certificate, String& dst)
{
    static constexpr auto cPEMBeginCert = "-----BEGIN CERTIFICATE-----\n";
    static constexpr auto cPEMEndCert   = "-----END CERTIFICATE-----\n";

    size_t olen = 0;

    if (auto ret = mbedtls_pem_write_buffer(cPEMBeginCert, cPEMEndCert, certificate.mRaw.Get(), certificate.mRaw.Size(),
            reinterpret_cast<uint8_t*>(dst.Get()), dst.Size(), &olen);
        ret != 0) {
        return AOS_ERROR_WRAP(ret);
    }

    if (olen < 1) {
        return AOS_ERROR_WRAP(ErrorEnum::eFailed);
    }

    (void)dst.Resize(olen - 1);

    return ErrorEnum::eNone;
}

Error MbedTLSCryptoProvider::DERToX509Cert(const Array<uint8_t>& derBlob, x509::Certificate& resultCert)
{
    mbedtls_x509_crt crt;

    LOG_DBG() << "Convert certs from DER to x509";

    mbedtls_x509_crt_init(&crt);
    [[maybe_unused]] auto freeCRT = DeferRelease(&crt, mbedtls_x509_crt_free);

    if (auto ret = mbedtls_x509_crt_parse_der(&crt, derBlob.Get(), derBlob.Size()); ret != 0) {
        return AOS_ERROR_WRAP(ret);
    }

    return ParseX509Certs(&crt, resultCert);
}

Error MbedTLSCryptoProvider::ASN1EncodeDN(const String& commonName, Array<uint8_t>& result)
{
    mbedtls_asn1_named_data* dn {};

    if (auto ret = mbedtls_x509_string_to_names(&dn, commonName.CStr()); ret != 0) {
        return AOS_ERROR_WRAP(ret);
    }

    [[maybe_unused]] auto freeDN = DeferRelease(&dn, mbedtls_asn1_free_named_data_list);

    (void)result.Resize(result.MaxSize());

    uint8_t* start = result.Get();
    uint8_t* p     = start + result.Size();

    if (auto ret = mbedtls_x509_write_names(&p, start, dn); ret < 0) {
        return AOS_ERROR_WRAP(ret);
    }

    size_t len = start + result.Size() - p;

    (void)memmove(start, p, len);

    return result.Resize(len);
}

Error MbedTLSCryptoProvider::ASN1DecodeDN(const Array<uint8_t>& dn, String& result)
{
    mbedtls_asn1_named_data tmpDN = {};

    auto*  p   = const_cast<uint8_t*>(dn.begin()); // NOSONAR cpp:M23_090
    size_t tmp = 0;

    if (auto ret = mbedtls_asn1_get_tag(&p, dn.end(), &tmp, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE);
        ret != 0) {
        return ret;
    }

    if (auto nameRet = mbedtls_x509_get_name(&p, dn.end(), &tmpDN); nameRet != 0) {
        return nameRet;
    }

    (void)result.Resize(result.MaxSize());

    int32_t len = mbedtls_x509_dn_gets(result.Get(), result.Size(), &tmpDN);
    mbedtls_asn1_free_named_data_list_shallow(tmpDN.next);

    if (len < 0) {
        return len;
    }

    return result.Resize(len);
}

RetWithError<SharedPtr<PrivateKeyItf>> MbedTLSCryptoProvider::PEMToX509PrivKey(const String& pemBlob)
{
    LOG_ERR() << "Create private key from PEM";

    auto res = MakeShared<MbedTLSRSAPrivKey>(mAllocator);
    if (!res) {
        return {{}, ErrorEnum::eNoMemory};
    }

    if (auto err = res->Init(pemBlob); !err.IsNone()) {
        return {{}, err};
    }

    return {res, ErrorEnum::eNone};
}

Error MbedTLSCryptoProvider::ASN1EncodeObjectIds(const Array<asn1::ObjectIdentifier>& src, Array<uint8_t>& asn1Value)
{
    (void)asn1Value.Resize(asn1Value.MaxSize());

    const uint8_t* start = asn1Value.Get();
    uint8_t*       p     = asn1Value.Get() + asn1Value.Size();

    int32_t len = crypto::ASN1EncodeObjectIds(src, &p, start);
    if (len < 0) {
        return len;
    }

    (void)memmove(asn1Value.Get(), p, len);

    return asn1Value.Resize(len);
}

Error MbedTLSCryptoProvider::ASN1EncodeBigInt(const Array<uint8_t>& number, Array<uint8_t>& asn1Value)
{
    (void)asn1Value.Resize(asn1Value.MaxSize());
    uint8_t* p = asn1Value.Get() + asn1Value.Size();

    int32_t len = crypto::ASN1EncodeBigInt(number, &p, asn1Value.Get());
    if (len < 0) {
        return len;
    }

    (void)memmove(asn1Value.Get(), p, len);

    return asn1Value.Resize(len);
}

Error MbedTLSCryptoProvider::ASN1EncodeDERSequence(const Array<Array<uint8_t>>& items, Array<uint8_t>& asn1Value)
{
    (void)asn1Value.Resize(asn1Value.MaxSize());

    const uint8_t* start = asn1Value.Get();
    uint8_t*       p     = asn1Value.Get() + asn1Value.Size();

    int32_t len = crypto::ASN1EncodeDERSequence(items, &p, start);
    if (len < 0) {
        return len;
    }

    (void)memmove(asn1Value.Get(), p, len);

    return asn1Value.Resize(len);
}

Error MbedTLSCryptoProvider::ASN1DecodeOctetString(const Array<uint8_t>& src, Array<uint8_t>& dst)
{
    return crypto::ASN1RemoveTag(src, dst, MBEDTLS_ASN1_OCTET_STRING);
}

Error MbedTLSCryptoProvider::ASN1DecodeOID(const Array<uint8_t>& inOID, Array<uint8_t>& dst)
{
    return crypto::ASN1RemoveTag(inOID, dst, MBEDTLS_ASN1_OID);
}

RetWithError<UniquePtr<HashItf>> MbedTLSCryptoProvider::CreateHash(const Hash& algorithm)
{
    auto alg = PSA_ALG_NONE;

    switch (algorithm.GetValue()) {
    case HashEnum::eSHA1:
        alg = PSA_ALG_SHA_1;
        break;

    case HashEnum::eSHA224:
        alg = PSA_ALG_SHA_224;
        break;

    case HashEnum::eSHA256:
        alg = PSA_ALG_SHA_256;
        break;

    case HashEnum::eSHA384:
        alg = PSA_ALG_SHA_384;
        break;

    case HashEnum::eSHA512:
        alg = PSA_ALG_SHA_512;
        break;

    case HashEnum::eSHA512_224:
        alg = PSA_ALG_SHA_512_224;
        break;

    case HashEnum::eSHA512_256:
        alg = PSA_ALG_SHA_512_256;
        break;

    case HashEnum::eSHA3_224:
        alg = PSA_ALG_SHA3_224;
        break;

    case HashEnum::eSHA3_256:
        alg = PSA_ALG_SHA3_256;
        break;
    case HashEnum::eNone:
    default:
        return {nullptr, ErrorEnum::eNotSupported};
    }

    auto hasher = MakeUnique<MBedTLSHash>(mAllocator, alg);
    if (!hasher) {
        return {nullptr, ErrorEnum::eNoMemory};
    }

    if (auto err = hasher->Init(); !err.IsNone()) {
        return {nullptr, AOS_ERROR_WRAP(err)};
    }

    return {UniquePtr<HashItf>(Move(hasher)), ErrorEnum::eNone};
}

RetWithError<uint64_t> MbedTLSCryptoProvider::RandInt(uint64_t maxValue)
{
    mbedtls_ctr_drbg_context ctrDrbg;
    mbedtls_entropy_context  entropy;

    mbedtls_ctr_drbg_init(&ctrDrbg);
    mbedtls_entropy_init(&entropy);

    [[maybe_unused]] auto freeDRBG    = DeferRelease(&ctrDrbg, mbedtls_ctr_drbg_free);
    [[maybe_unused]] auto freeEntropy = DeferRelease(&entropy, mbedtls_entropy_free);

    if (auto ret = mbedtls_ctr_drbg_seed(&ctrDrbg, mbedtls_entropy_func, &entropy, nullptr, 0); ret != 0) {
        return {0, AOS_ERROR_WRAP(ret)};
    }

    uint64_t result = 0;

    if (auto ret = mbedtls_ctr_drbg_random(&ctrDrbg, reinterpret_cast<uint8_t*>(&result), sizeof(result)); ret != 0) {
        return {0, AOS_ERROR_WRAP(ret)};
    }

    return result % maxValue;
}

Error MbedTLSCryptoProvider::RandBuffer(Array<uint8_t>& buffer, size_t size)
{
    if (size == 0) {
        size = buffer.MaxSize();
    }

    mbedtls_ctr_drbg_context ctrDrbg;
    mbedtls_entropy_context  entropy;

    mbedtls_ctr_drbg_init(&ctrDrbg);
    mbedtls_entropy_init(&entropy);

    [[maybe_unused]] auto freeDRBG    = DeferRelease(&ctrDrbg, mbedtls_ctr_drbg_free);
    [[maybe_unused]] auto freeEntropy = DeferRelease(&entropy, mbedtls_entropy_free);

    if (auto ret = mbedtls_ctr_drbg_seed(&ctrDrbg, mbedtls_entropy_func, &entropy, nullptr, 0); ret != 0) {
        return AOS_ERROR_WRAP(ret);
    }

    (void)buffer.Resize(size);
    if (auto ret = mbedtls_ctr_drbg_random(&ctrDrbg, buffer.Get(), size); ret != 0) {
        return AOS_ERROR_WRAP(ret);
    }

    return ErrorEnum::eNone;
}

RetWithError<uuid::UUID> MbedTLSCryptoProvider::CreateUUIDv4()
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

RetWithError<uuid::UUID> MbedTLSCryptoProvider::CreateUUIDv5(const uuid::UUID& space, const Array<uint8_t>& name)
{
    constexpr auto cUUIDVersion = 5;

    StaticArray<uint8_t, cSHA1InputDataSize> buffer = space;

    if (auto err = buffer.Insert(buffer.end(), name.begin(), name.end()); !err.IsNone()) {
        return {{}, AOS_ERROR_WRAP(err)};
    }

    StaticArray<uint8_t, cSHA1DigestSize> sha1;

    (void)sha1.Resize(sha1.MaxSize());

    if (auto ret = mbedtls_sha1(buffer.Get(), buffer.Size(), sha1.Get()); ret != 0) {
        return {{}, AOS_ERROR_WRAP(ret)};
    }

    // copy lowest 16 bytes
    uuid::UUID result = Array<uint8_t>(sha1.Get(), uuid::cUUIDSize);

    // The version of the UUID will be the lower 4 bits of cUUIDVersion
    result[6] = (result[6] & 0x0f) | static_cast<uint8_t>((cUUIDVersion & 0xf) << 4);
    result[8] = (result[8] & 0x3f) | 0x80; // RFC 4122 variant

    return result;
}

template <typename Cipher>
RetWithError<UniquePtr<AESCipherItf>> MbedTLSCryptoProvider::CreateAESCipher(
    const Array<uint8_t>& key, const Array<uint8_t>& iv, bool encrypt)
{
    auto cipher = MakeUnique<Cipher>(mAllocator);
    if (!cipher) {
        return {{}, ErrorEnum::eNoMemory};
    }

    if (auto err = cipher->Init(key, iv, encrypt); !err.IsNone()) {
        return {{}, err};
    }

    return {UniquePtr<AESCipherItf>(Move(cipher)), ErrorEnum::eNone};
}

RetWithError<UniquePtr<AESCipherItf>> MbedTLSCryptoProvider::CreateAESCipher(
    const String& mode, const Array<uint8_t>& key, const Array<uint8_t>& iv, bool encrypt)
{
    if (mode == "CBC") {
        return CreateAESCipher<MbedTLSAESCBCCipher>(key, iv, encrypt);
    }

    if (mode == "GCM") {
        return CreateAESCipher<MbedTLSAESGCMCipher>(key, iv, encrypt);
    }

    return {{}, AOS_ERROR_WRAP(ErrorEnum::eNotSupported)};
}

RetWithError<UniquePtr<AESCipherItf>> MbedTLSCryptoProvider::CreateAESEncoder(
    const String& mode, const Array<uint8_t>& key, const Array<uint8_t>& iv)
{
    return CreateAESCipher(mode, key, iv, true);
}

RetWithError<UniquePtr<AESCipherItf>> MbedTLSCryptoProvider::CreateAESDecoder(
    const String& mode, const Array<uint8_t>& key, const Array<uint8_t>& iv)
{
    return CreateAESCipher(mode, key, iv, false);
}

Error MbedTLSCryptoProvider::Verify(const Variant<ECDSAPublicKey, RSAPublicKey>& pubKey, const Hash& hashFunc,
    const x509::Padding& padding, const Array<uint8_t>& digest, const Array<uint8_t>& signature)
{
    if (digest.IsEmpty() || signature.IsEmpty()) {
        return AOS_ERROR_WRAP(ErrorEnum::eInvalidArgument);
    }

    struct SignatureVerifier : StaticVisitor<Error> {
    public:
        SignatureVerifier(mbedtls_md_type_t hash, const x509::Padding& padding, const Array<uint8_t>& digest,
            const Array<uint8_t>& signature)
            : mHash(hash)
            , mPadding(padding)
            , mDigest(&digest)
            , mSignature(&signature)
        {
        }

        Error Visit(const ECDSAPublicKey& pubKey) const { return VerifyECDSASignature(pubKey, *mDigest, *mSignature); }

        Error Visit(const RSAPublicKey& pubKey) const
        {
            return VerifyRSASignature(pubKey, mHash, mPadding, *mDigest, *mSignature);
        }

    private:
        mbedtls_md_type_t     mHash;
        x509::Padding         mPadding;
        const Array<uint8_t>* mDigest    = nullptr;
        const Array<uint8_t>* mSignature = nullptr;
    };

    auto hash = ConvertToMD(hashFunc);

    return pubKey.ApplyVisitor(SignatureVerifier(hash, padding, digest, signature));
}

Error MbedTLSCryptoProvider::Verify(const Array<x509::Certificate>& rootCerts,
    const Array<x509::Certificate>& intermCerts, const x509::VerifyOptions& options, const x509::Certificate& cert)
{
    Time curTime;
    if (!options.mCurrentTime.IsZero()) {
        curTime = options.mCurrentTime;
    } else {
        curTime = Time::Now();
    }

    mbedtls_x509_crt root;
    mbedtls_x509_crt interm;

    mbedtls_x509_crt_init(&root);
    mbedtls_x509_crt_init(&interm);
    [[maybe_unused]] auto releaseRoot   = DeferRelease(&root, mbedtls_x509_crt_free);
    [[maybe_unused]] auto releaseInterm = DeferRelease(&interm, mbedtls_x509_crt_free);

    // Load root certificates.
    for (const auto& r : rootCerts) {
        if (auto ret = mbedtls_x509_crt_parse(&root, r.mRaw.Get(), r.mRaw.Size()); ret != 0) {
            return AOS_ERROR_WRAP(ret);
        }
    }

    // Load intermediate certificates.
    if (auto ret = mbedtls_x509_crt_parse(&interm, cert.mRaw.Get(), cert.mRaw.Size()); ret != 0) {
        return AOS_ERROR_WRAP(ret);
    }

    for (const auto& i : intermCerts) {
        if (auto ret = mbedtls_x509_crt_parse(&interm, i.mRaw.Get(), i.mRaw.Size()); ret != 0) {
            return AOS_ERROR_WRAP(ret);
        }
    }

    // Verify  target certificate.
    uint32_t flags = 0;

    if (auto ret = mbedtls_x509_crt_verify(
            &interm, &root, nullptr, nullptr, &flags, &MbedTLSCryptoProvider::VerifyTime, &curTime);
        ret != 0) {
        char vrfyBuff[256] {};
        (void)mbedtls_x509_crt_verify_info(vrfyBuff, sizeof(vrfyBuff), "", flags);

        return AOS_ERROR_WRAP(Error(ErrorEnum::eFailed, vrfyBuff));
    }

    return ErrorEnum::eNone;
}

asn1::ASN1ParseResult MbedTLSCryptoProvider::ReadStruct(
    const Array<uint8_t>& data, const asn1::ASN1ParseOptions& opt, asn1::ASN1ReaderItf& asn1reader)
{
    if (opt.mOptional && data.IsEmpty()) {
        return {ErrorEnum::eNone, {}};
    }

    auto*          p   = const_cast<uint8_t*>(data.Get()); // NOSONAR cpp:M23_090
    const uint8_t* end = p + data.Size();

    // Read tag
    if (p >= end) {
        return {AOS_ERROR_WRAP(ErrorEnum::eFailed), {}};
    }

    int32_t tag           = *p++;
    int32_t xclass        = tag & MBEDTLS_ASN1_TAG_CLASS_MASK;
    int32_t tagnum        = tag & MBEDTLS_ASN1_TAG_VALUE_MASK;
    bool    isConstructed = (tag & MBEDTLS_ASN1_CONSTRUCTED) != 0;

    // Validate tag if specified
    if (opt.mTag.HasValue()) {
        if (opt.mTag.GetValue() != tagnum) {
            if (opt.mOptional) {
                return {AOS_ERROR_WRAP(ErrorEnum::eNotFound), data};
            } else {
                return {AOS_ERROR_WRAP(Error(ErrorEnum::eFailed, "tag doesn't match")), {}};
            }
        }
    } else {
        if (!(xclass == cMbedTLSASN1Universal && isConstructed
                && (tagnum == MBEDTLS_ASN1_SEQUENCE || tagnum == MBEDTLS_ASN1_SET))) {
            if (opt.mOptional) {
                return {AOS_ERROR_WRAP(ErrorEnum::eNotFound), data};
            } else {
                return {AOS_ERROR_WRAP(Error(ErrorEnum::eFailed, "bad tag for struct")), {}};
            }
        }
    }

    if (!isConstructed) {
        return {AOS_ERROR_WRAP(Error(ErrorEnum::eFailed, "expected constructed ASN.1 element")), {}};
    }

    // Read length
    size_t len = 0;

    if (auto ret = mbedtls_asn1_get_len(&p, end, &len); ret != 0) {
        return {AOS_ERROR_WRAP(ErrorEnum::eFailed), {}};
    }

    if (auto offset = static_cast<size_t>(p - data.Get()); data.Size() < len + offset) {
        return {AOS_ERROR_WRAP(Error(ErrorEnum::eFailed, "insufficient data size for ASN.1 content")), {}};
    }

    // Pass content to reader
    auto content = Array<uint8_t>(p, len);
    auto value   = asn1::ASN1Value {xclass, tagnum, isConstructed, content};

    if (auto err = asn1reader.OnASN1Element(value); !err.IsNone()) {
        return {err, {}};
    }

    p += len;

    // Return remaining data
    auto remaining = Array<uint8_t>(p, end - p);

    return {ErrorEnum::eNone, remaining};
}

asn1::ASN1ParseResult MbedTLSCryptoProvider::ReadSet(
    const Array<uint8_t>& data, const asn1::ASN1ParseOptions& opt, asn1::ASN1ReaderItf& asn1reader)
{
    return ReadASN1Container(data, opt, asn1reader, MBEDTLS_ASN1_SET);
}

asn1::ASN1ParseResult MbedTLSCryptoProvider::ReadSequence(
    const Array<uint8_t>& data, const asn1::ASN1ParseOptions& opt, asn1::ASN1ReaderItf& asn1reader)
{
    return ReadASN1Container(data, opt, asn1reader, MBEDTLS_ASN1_SEQUENCE);
}

asn1::ASN1ParseResult MbedTLSCryptoProvider::ReadInteger(
    const Array<uint8_t>& data, const asn1::ASN1ParseOptions& opt, int32_t& value)
{
    if (opt.mOptional && data.IsEmpty()) {
        return {ErrorEnum::eNotFound, data};
    }

    const uint8_t* p   = data.Get();
    const uint8_t* end = p + data.Size();

    if (auto ret = mbedtls_asn1_get_int(const_cast<uint8_t**>(&p), end, &value); ret != 0) { // NOSONAR cpp:M23_090
        if (opt.mOptional) {
            return {AOS_ERROR_WRAP(ErrorEnum::eNotFound), data};
        }

        return {AOS_ERROR_WRAP(Error(ErrorEnum::eFailed, "failed to parse INTEGER")), {}};
    }

    // Remaining data
    auto remaining = Array<uint8_t>(p, end - p);

    return {ErrorEnum::eNone, remaining};
}

asn1::ASN1ParseResult MbedTLSCryptoProvider::ReadBigInt(
    const Array<uint8_t>& data, const asn1::ASN1ParseOptions& opt, Array<uint8_t>& result)
{
    if (opt.mOptional && data.IsEmpty()) {
        return {ErrorEnum::eNotFound, data};
    }

    const uint8_t* p   = data.Get();
    const uint8_t* end = p + data.Size();

    mbedtls_mpi mpi;
    mbedtls_mpi_init(&mpi);
    [[maybe_unused]] auto mpiRelease = DeferRelease(&mpi, mbedtls_mpi_free);

    if (auto ret = mbedtls_asn1_get_mpi(const_cast<uint8_t**>(&p), end, &mpi); ret != 0) { // NOSONAR cpp:M23_090
        if (opt.mOptional) {
            return {AOS_ERROR_WRAP(ErrorEnum::eNotFound), data};
        }
        return {AOS_ERROR_WRAP(Error(ErrorEnum::eFailed, "failed to parse BIG INTEGER")), {}};
    }

    // Export MPI to big-endian byte array
    size_t mpiLen = mbedtls_mpi_size(&mpi);
    if (auto err = result.Resize(mpiLen); !err.IsNone()) {
        return {AOS_ERROR_WRAP(err), {}};
    }

    (void)mbedtls_mpi_write_binary(&mpi, result.Get(), mpiLen);

    // Remaining data
    auto remaining = Array<uint8_t>(p, end - p);

    return {ErrorEnum::eNone, remaining};
}

asn1::ASN1ParseResult MbedTLSCryptoProvider::ReadOID(
    const Array<uint8_t>& data, const asn1::ASN1ParseOptions& opt, asn1::ObjectIdentifier& oid)
{
    if (opt.mOptional && data.IsEmpty()) {
        return {ErrorEnum::eNotFound, data};
    }

    const uint8_t* p   = data.Get();
    const uint8_t* end = p + data.Size();

    mbedtls_asn1_buf buf {};

    // Parse the OID tag and length
    auto ret = mbedtls_asn1_get_tag(const_cast<uint8_t**>(&p), end, &buf.len, MBEDTLS_ASN1_OID); // NOSONAR cpp:M23_090
    if (ret != 0) {
        if (opt.mOptional) {
            return {AOS_ERROR_WRAP(ErrorEnum::eNotFound), data};
        }

        return {AOS_ERROR_WRAP(Error(ErrorEnum::eFailed, "failed to parse OID")), {}};
    }

    buf.tag = MBEDTLS_ASN1_OID;
    buf.p   = const_cast<uint8_t*>(p); // NOSONAR cpp:M23_090

    // Convert DER bytes to dotted string
    if (auto err = oid.Resize(oid.MaxSize()); !err.IsNone()) {
        return {AOS_ERROR_WRAP(err), {}};
    }

    ret = mbedtls_oid_get_numeric_string(oid.Get(), oid.Size(), &buf);
    if (ret < 0) {
        return {AOS_ERROR_WRAP(Error(ErrorEnum::eFailed, "failed to convert OID to string")), {}};
    }

    (void)oid.Resize(ret);

    // Remaining data
    p += buf.len;
    auto remaining = Array<uint8_t>(p, end - p);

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
asn1::ASN1ParseResult MbedTLSCryptoProvider::ReadAID(
    const Array<uint8_t>& data, const asn1::ASN1ParseOptions& opt, asn1::AlgorithmIdentifier& aid)
{
    if (opt.mOptional && data.IsEmpty()) {
        aid = {};

        return {ErrorEnum::eNotFound, data};
    }

    struct AIDReader : asn1::ASN1ReaderItf {
        asn1::AlgorithmIdentifier& aid;
        MbedTLSCryptoProvider&     provider;

        AIDReader(asn1::AlgorithmIdentifier& a, MbedTLSCryptoProvider& p)
            : aid(a)
            , provider(p)
        {
        }

        Error OnASN1Element(const asn1::ASN1Value& value) override
        {
            if (value.mTagClass != cMbedTLSASN1Universal || value.mTagNumber != MBEDTLS_ASN1_SEQUENCE
                || !value.mIsConstructed) {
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
    seqOpt.mTag = MBEDTLS_ASN1_SEQUENCE;

    return ReadStruct(data, seqOpt, reader);
}

asn1::ASN1ParseResult MbedTLSCryptoProvider::ReadOctetString(
    const Array<uint8_t>& data, const asn1::ASN1ParseOptions& opt, Array<uint8_t>& result)
{
    if (opt.mOptional && data.IsEmpty()) {
        return {ErrorEnum::eNotFound, data};
    }

    const uint8_t* p   = data.Get();
    const uint8_t* end = p + data.Size();

    size_t len = 0;
    if (auto ret = mbedtls_asn1_get_tag(const_cast<uint8_t**>(&p), end, &len, // NOSONAR cpp:M23_090
            MBEDTLS_ASN1_OCTET_STRING);
        ret != 0) {
        if (opt.mOptional) {
            return {AOS_ERROR_WRAP(ErrorEnum::eNotFound), data};
        }

        return {AOS_ERROR_WRAP(Error(ErrorEnum::eFailed, "failed to parse OCTET STRING")), {}};
    }

    if (len > result.MaxSize()) {
        return {AOS_ERROR_WRAP(Error(ErrorEnum::eFailed, "OCTET STRING too large")), {}};
    }

    if (auto err = result.Resize(len); !err.IsNone()) {
        return {AOS_ERROR_WRAP(err), {}};
    }

    (void)memcpy(result.Get(), p, len);

    // Remaining data after the OCTET STRING
    p += len;
    auto remaining = Array<uint8_t>(p, end - p);

    return {ErrorEnum::eNone, remaining};
}

asn1::ASN1ParseResult MbedTLSCryptoProvider::ReadRawValue(
    const Array<uint8_t>& data, const asn1::ASN1ParseOptions& opt, asn1::ASN1Value& result)
{
    if (opt.mOptional && data.IsEmpty()) {
        return {ErrorEnum::eNotFound, data};
    }

    const uint8_t* p = data.Get();

    int64_t len           = 0;
    int32_t tag           = 0;
    int32_t xclass        = 0;
    bool    isConstructed = false;

    if (auto err = GetASN1Object(&p, len, tag, xclass, isConstructed, data.Size()); !err.IsNone()) {
        if (opt.mOptional) {
            return {AOS_ERROR_WRAP(ErrorEnum::eNotFound), data};
        }
        return {err, {}};
    }

    // Validate tag if specified.
    if (opt.mTag.HasValue() && opt.mTag.GetValue() != tag) {
        if (opt.mOptional) {
            return {AOS_ERROR_WRAP(ErrorEnum::eNotFound), data};
        } else {
            return {AOS_ERROR_WRAP(Error(ErrorEnum::eFailed, "tag doesn't match")), {}};
        }
    }

    auto offset = static_cast<size_t>(p - data.Get());
    if (data.Size() < len + offset) {
        return {AOS_ERROR_WRAP(Error(ErrorEnum::eFailed, "insufficient data size")), {}};
    }

    // Fill ASN1Value.
    result = asn1::ASN1Value {xclass, tag, isConstructed, Array<uint8_t>(p, len)};

    // Remaining data after this element
    auto remaining = Array<uint8_t>(data.Get() + offset + len, data.Size() - offset - len);

    return {ErrorEnum::eNone, remaining};
}

/***********************************************************************************************************************
 * MBedTLSHash implementation
 **********************************************************************************************************************/

MbedTLSCryptoProvider::MBedTLSHash::MBedTLSHash(psa_algorithm_t algorithm)
    : mAlgorithm(algorithm)
{
}

Error MbedTLSCryptoProvider::MBedTLSHash::Init()
{
    if (auto ret = psa_hash_setup(&mOperation, mAlgorithm); ret != PSA_SUCCESS) {
        return AOS_ERROR_WRAP(ret);
    }

    return ErrorEnum::eNone;
}

Error MbedTLSCryptoProvider::MBedTLSHash::Update(const Array<uint8_t>& data)
{
    if (auto ret = psa_hash_update(&mOperation, data.begin(), data.Size()); ret != PSA_SUCCESS) {
        return AOS_ERROR_WRAP(ret);
    }

    return ErrorEnum::eNone;
}

Error MbedTLSCryptoProvider::MBedTLSHash::Finalize(Array<uint8_t>& hash)
{
    size_t hashSize = 0;

    (void)hash.Resize(hash.MaxSize());

    if (auto ret = psa_hash_finish(&mOperation, hash.Get(), hash.Size(), &hashSize); ret != PSA_SUCCESS) {
        return AOS_ERROR_WRAP(ret);
    }

    (void)hash.Resize(hashSize);

    return ErrorEnum::eNone;
}

MbedTLSCryptoProvider::MBedTLSHash::~MBedTLSHash()
{
    (void)psa_hash_abort(&mOperation);
}

/***********************************************************************************************************************
 * MbedTLSAESCipher: common streaming
 **********************************************************************************************************************/

Error MbedTLSCryptoProvider::MbedTLSAESCipher::Init(const Array<uint8_t>& key, const Array<uint8_t>& iv, bool encrypt)
{
    if (iv.Size() != GetIVSize()) {
        return AOS_ERROR_WRAP(ErrorEnum::eInvalidArgument);
    }

    // the cipher info exists only for the supported key sizes
    const auto* info
        = mbedtls_cipher_info_from_values(MBEDTLS_CIPHER_ID_AES, static_cast<int32_t>(key.Size() * 8), GetMode());
    if (!info) {
        return AOS_ERROR_WRAP(ErrorEnum::eInvalidArgument);
    }

    mbedtls_cipher_init(&mCtx);

    auto ret = mbedtls_cipher_setup(&mCtx, info);
    if (ret == 0) {
        ret = ConfigureContext(mCtx);
    }

    if (ret == 0) {
        ret = mbedtls_cipher_setkey(
            &mCtx, key.Get(), static_cast<int32_t>(key.Size() * 8), encrypt ? MBEDTLS_ENCRYPT : MBEDTLS_DECRYPT);
    }

    if (ret == 0) {
        ret = mbedtls_cipher_set_iv(&mCtx, iv.Get(), iv.Size());
    }

    if (ret == 0) {
        ret = mbedtls_cipher_reset(&mCtx);
    }

    if (ret != 0) {
        mbedtls_cipher_free(&mCtx);

        return AOS_ERROR_WRAP(ErrorEnum::eFailed);
    }

    mEncrypt     = encrypt;
    mInitialized = true;

    return ErrorEnum::eNone;
}

int32_t MbedTLSCryptoProvider::MbedTLSAESCipher::ConfigureContext(mbedtls_cipher_context_t& ctx)
{
    (void)ctx;

    return 0;
}

Error MbedTLSCryptoProvider::MbedTLSAESCipher::CheckDecryptInput(const Array<uint8_t>& input) const
{
    (void)input;

    return ErrorEnum::eNone;
}

Error MbedTLSCryptoProvider::MbedTLSAESCipher::OnFinished(mbedtls_cipher_context_t& ctx, bool encrypt)
{
    (void)ctx;
    (void)encrypt;

    return ErrorEnum::eNone;
}

Error MbedTLSCryptoProvider::MbedTLSAESCipher::EncryptBlock(const Array<uint8_t>& input, Array<uint8_t>& output)
{
    if (!mInitialized || !mEncrypt) {
        return AOS_ERROR_WRAP(ErrorEnum::eWrongState);
    }

    if (input.IsEmpty()) {
        return AOS_ERROR_WRAP(ErrorEnum::eInvalidArgument);
    }

    return Update(input, output);
}

Error MbedTLSCryptoProvider::MbedTLSAESCipher::DecryptBlock(const Array<uint8_t>& input, Array<uint8_t>& output)
{
    if (!mInitialized || mEncrypt) {
        return AOS_ERROR_WRAP(ErrorEnum::eWrongState);
    }

    if (auto err = CheckDecryptInput(input); !err.IsNone()) {
        return err;
    }

    return Update(input, output);
}

Error MbedTLSCryptoProvider::MbedTLSAESCipher::Update(const Array<uint8_t>& input, Array<uint8_t>& output)
{
    (void)output.Resize(output.MaxSize());

    size_t outLen = 0;
    if (auto ret = mbedtls_cipher_update(&mCtx, input.Get(), input.Size(), output.Get(), &outLen); ret != 0) {
        return AOS_ERROR_WRAP(ErrorEnum::eFailed);
    }

    (void)output.Resize(outLen);

    return ErrorEnum::eNone;
}

Error MbedTLSCryptoProvider::MbedTLSAESCipher::Finalize(Array<uint8_t>& output)
{
    if (!mInitialized) {
        return AOS_ERROR_WRAP(ErrorEnum::eWrongState);
    }

    (void)output.Resize(output.MaxSize());

    size_t outLen = 0;

    auto err = mbedtls_cipher_finish(&mCtx, output.Get(), &outLen) == 0 ? Error(ErrorEnum::eNone)
                                                                        : AOS_ERROR_WRAP(ErrorEnum::eFailed);

    if (err.IsNone()) {
        (void)output.Resize(outLen);

        err = OnFinished(mCtx, mEncrypt);
    }

    // the cipher can't be used after it is finalized, even if the finalization failed (e.g. authentication)
    Release();

    return err;
}

void MbedTLSCryptoProvider::MbedTLSAESCipher::Release()
{
    if (mInitialized) {
        mbedtls_cipher_free(&mCtx);
        mInitialized = false;
    }
}

MbedTLSCryptoProvider::MbedTLSAESCipher::~MbedTLSAESCipher()
{
    Release();
}

/***********************************************************************************************************************
 * MbedTLSAESCBCCipher
 **********************************************************************************************************************/

int32_t MbedTLSCryptoProvider::MbedTLSAESCBCCipher::ConfigureContext(mbedtls_cipher_context_t& ctx)
{
    return mbedtls_cipher_set_padding_mode(&ctx, MBEDTLS_PADDING_PKCS7);
}

Error MbedTLSCryptoProvider::MbedTLSAESCBCCipher::CheckDecryptInput(const Array<uint8_t>& input) const
{
    if ((input.Size() % AESCipherItf::cBlockSize) != 0) {
        return AOS_ERROR_WRAP(ErrorEnum::eInvalidArgument);
    }

    return ErrorEnum::eNone;
}

/***********************************************************************************************************************
 * MbedTLSAESGCMCipher
 **********************************************************************************************************************/

Error MbedTLSCryptoProvider::MbedTLSAESGCMCipher::SetTag(const Array<uint8_t>& tag)
{
    if (!IsInitialized() || IsEncrypt()) {
        return AOS_ERROR_WRAP(ErrorEnum::eWrongState);
    }

    if (tag.Size() != AESCipherItf::cGCMTagSize) {
        return AOS_ERROR_WRAP(ErrorEnum::eInvalidArgument);
    }

    mTag    = tag;
    mTagSet = true;

    return ErrorEnum::eNone;
}

Error MbedTLSCryptoProvider::MbedTLSAESGCMCipher::GetTag(Array<uint8_t>& tag)
{
    if (!IsEncrypt() || !mTagSet) {
        return AOS_ERROR_WRAP(ErrorEnum::eWrongState);
    }

    return tag.Assign(mTag);
}

Error MbedTLSCryptoProvider::MbedTLSAESGCMCipher::OnFinished(mbedtls_cipher_context_t& ctx, bool encrypt)
{
    if (encrypt) {
        (void)mTag.Resize(AESCipherItf::cGCMTagSize);

        mTagSet = mbedtls_cipher_write_tag(&ctx, mTag.Get(), mTag.Size()) == 0;

        return mTagSet ? Error(ErrorEnum::eNone) : AOS_ERROR_WRAP(ErrorEnum::eFailed);
    }

    if (!mTagSet) {
        return AOS_ERROR_WRAP(ErrorEnum::eWrongState);
    }

    if (mbedtls_cipher_check_tag(&ctx, mTag.Get(), mTag.Size()) != 0) {
        return AOS_ERROR_WRAP(Error(ErrorEnum::eFailed, "authentication failed"));
    }

    return ErrorEnum::eNone;
}

/***********************************************************************************************************************
 * MbedTLSRSAPrivKey implementation
 **********************************************************************************************************************/
MbedTLSCryptoProvider::MbedTLSRSAPrivKey::MbedTLSRSAPrivKey()
{
    mbedtls_pk_init(&mPrivKey);
}

Error MbedTLSCryptoProvider::MbedTLSRSAPrivKey::Init(const String& pemBlob)
{
    if (auto err = ParsePrivateKey(pemBlob, mPrivKey); !err.IsNone()) {
        return err;
    }

    return ErrorEnum::eNone;
}

const PublicKeyItf& MbedTLSCryptoProvider::MbedTLSRSAPrivKey::GetPublic() const
{
    assert(false);

    // cppcheck-suppress nullPointer
    return *static_cast<PublicKeyItf*>(nullptr);
}

Error MbedTLSCryptoProvider::MbedTLSRSAPrivKey::Sign(
    const Array<uint8_t>& digest, const SignOptions& options, Array<uint8_t>& signature) const
{
    (void)digest;
    (void)options;
    (void)signature;

    return AOS_ERROR_WRAP(ErrorEnum::eNotSupported);
}

Error MbedTLSCryptoProvider::MbedTLSRSAPrivKey::Decrypt(
    const Array<uint8_t>& cipher, const DecryptionOptions& options, Array<uint8_t>& result) const
{
    struct Decoder : StaticVisitor<Error> {
        Decoder(mbedtls_pk_context* pkey, mbedtls_ctr_drbg_context* drbg, const Array<uint8_t>& cipher,
            Array<uint8_t>& result)
            : mPrivKey(pkey)
            , mDRBG(drbg)
            , mCipher(cipher)
            , mResult(result)
        {
        }

        Error Visit(const PKCS1v15DecryptionOptions& opts) const
        {
            if (opts.mKeySize != 0) {
                return AOS_ERROR_WRAP(ErrorEnum::eNotSupported);
            }

            if (!mbedtls_pk_can_do(mPrivKey, MBEDTLS_PK_RSA)) {
                return AOS_ERROR_WRAP(ErrorEnum::eNotSupported);
            }

            auto rsa = mbedtls_pk_rsa(*mPrivKey);
            (void)mResult.Resize(mResult.MaxSize());

            size_t olen = 0;
            if (auto ret = mbedtls_rsa_pkcs1_decrypt(
                    rsa, mbedtls_ctr_drbg_random, mDRBG, &olen, mCipher.Get(), mResult.Get(), mResult.Size());
                ret != 0) {
                return AOS_ERROR_WRAP(ErrorEnum::eFailed);
            }

            (void)mResult.Resize(olen);

            return ErrorEnum::eNone;
        }

        Error Visit(const OAEPDecryptionOptions& opts) const
        {
            if (!mbedtls_pk_can_do(mPrivKey, MBEDTLS_PK_RSA))
                return AOS_ERROR_WRAP(ErrorEnum::eNotSupported);

            auto rsa = mbedtls_pk_rsa(*mPrivKey);

            // configure padding mode + hash
            if (mbedtls_md_type_t mdType = ConvertToMD(opts.mHash);
                mbedtls_rsa_set_padding(rsa, MBEDTLS_RSA_PKCS_V21, mdType) != 0) {
                return AOS_ERROR_WRAP(ErrorEnum::eFailed);
            }

            (void)mResult.Resize(mResult.MaxSize());

            size_t olen = 0;
            if (auto ret = mbedtls_rsa_rsaes_oaep_decrypt(rsa, mbedtls_ctr_drbg_random, mDRBG, nullptr, 0, &olen,
                    mCipher.Get(), mResult.Get(), mResult.Size());
                ret != 0) {
                return AOS_ERROR_WRAP(ErrorEnum::eFailed);
            }

            (void)mResult.Resize(olen);

            return ErrorEnum::eNone;
        }

        mbedtls_pk_context*       mPrivKey = nullptr;
        mbedtls_ctr_drbg_context* mDRBG    = nullptr;

        const Array<uint8_t>& mCipher;
        Array<uint8_t>&       mResult;
    };

    mbedtls_ctr_drbg_context ctrDrbg;
    mbedtls_entropy_context  entropy;

    mbedtls_ctr_drbg_init(&ctrDrbg);
    [[maybe_unused]] auto freeDRBG = DeferRelease(&ctrDrbg, mbedtls_ctr_drbg_free);

    mbedtls_entropy_init(&entropy);
    [[maybe_unused]] auto freeEntropy = DeferRelease(&entropy, mbedtls_entropy_free);

    if (auto ret = SeedDRBG(ctrDrbg, entropy); ret != 0) {
        return AOS_ERROR_WRAP(ret);
    }

    return options.ApplyVisitor(Decoder {&mPrivKey, &ctrDrbg, cipher, result});
}

MbedTLSCryptoProvider::MbedTLSRSAPrivKey::~MbedTLSRSAPrivKey()
{
    mbedtls_pk_free(&mPrivKey);
}

/***********************************************************************************************************************
 * Private
 **********************************************************************************************************************/

int32_t MbedTLSCryptoProvider::VerifyTime(
    void* data, mbedtls_x509_crt* crt, int32_t, uint32_t* flags) // NOSONAR cpp:S995 - fixed external API signature
{
    const auto time = static_cast<Time*>(data);

    auto [curTime, err] = ConvertTime(*time);

    if (!err.IsNone()) {
        *flags |= MBEDTLS_X509_BADCERT_OTHER;

        return 1;
    }

    if (mbedtls_x509_time_cmp(&crt->valid_from, &curTime) > 0) {
        *flags |= MBEDTLS_X509_BADCERT_FUTURE;
    }

    if (mbedtls_x509_time_cmp(&crt->valid_to, &curTime) < 0) {
        *flags |= MBEDTLS_X509_BADCERT_EXPIRED;
    }

    return 0;
}

Error MbedTLSCryptoProvider::ParseX509Certs(const mbedtls_x509_crt* currentCrt, x509::Certificate& cert) const
{
    if (auto err = GetX509CertData(cert, currentCrt); !err.IsNone()) {
        return err;
    }

    if (auto err = ParseX509CertPublicKey(&currentCrt->pk, cert); !err.IsNone()) {
        return err;
    }

    if (auto err = GetX509CertSubjectAltNameURIs(cert, currentCrt); !err.IsNone()) {
        return err;
    }

    return GetX509CertExtensions(cert, currentCrt);
}

Error MbedTLSCryptoProvider::ParseX509CertPublicKey(const mbedtls_pk_context* pk, x509::Certificate& cert) const
{
    switch (mbedtls_pk_get_type(pk)) {
    case MBEDTLS_PK_RSA:
        return ParseRSAKey(mbedtls_pk_rsa(*pk), cert);

    case MBEDTLS_PK_ECKEY:
        return ParseECKey(mbedtls_pk_ec(*pk), cert);

    default:
        LOG_ERR() << "Unsupported certificate public key algorithm: type="
                  << static_cast<int32_t>(mbedtls_pk_get_type(pk)) << ", only RSA and ECDSA are supported";

        return AOS_ERROR_WRAP(ErrorEnum::eNotSupported);
    }
}

Error MbedTLSCryptoProvider::ParseECKey(const mbedtls_ecp_keypair* eckey, x509::Certificate& cert) const
{
    StaticArray<uint8_t, cECDSAParamsOIDSize> paramsOID;
    StaticArray<uint8_t, cECDSAPointDERSize>  ecPoint;

    size_t      len = 0;
    const char* oid = nullptr;

    auto ret = mbedtls_oid_get_oid_by_ec_grp(eckey->MBEDTLS_PRIVATE(grp).id, &oid, &len);
    if (ret != 0) {
        return AOS_ERROR_WRAP(ret);
    }

    if (auto err = paramsOID.Resize(len); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    (void)memcpy(paramsOID.Get(), oid, len);

    if (auto err = ecPoint.Resize(ecPoint.MaxSize()); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    ret = mbedtls_ecp_point_write_binary(&eckey->MBEDTLS_PRIVATE(grp), &eckey->MBEDTLS_PRIVATE(Q),
        MBEDTLS_ECP_PF_UNCOMPRESSED, &len, ecPoint.Get(), ecPoint.Size());
    if (ret != 0) {
        return AOS_ERROR_WRAP(ret);
    }

    if (auto err = ecPoint.Resize(len); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    cert.mPublicKey.SetValue<ECDSAPublicKey>(paramsOID, ecPoint);

    return ErrorEnum::eNone;
}

Error MbedTLSCryptoProvider::ParseRSAKey(const mbedtls_rsa_context* rsa, x509::Certificate& cert) const
{
    StaticArray<uint8_t, cRSAModulusSize>     n;
    StaticArray<uint8_t, cRSAPubExponentSize> e;
    mbedtls_mpi                               mpiN;
    mbedtls_mpi                               mpiE;

    mbedtls_mpi_init(&mpiN);
    mbedtls_mpi_init(&mpiE);

    [[maybe_unused]] auto freeN = DeferRelease(&mpiN, mbedtls_mpi_free);
    [[maybe_unused]] auto freeE = DeferRelease(&mpiE, mbedtls_mpi_free);

    if (auto ret = mbedtls_rsa_export(rsa, &mpiN, nullptr, nullptr, nullptr, &mpiE); ret != 0) {
        return AOS_ERROR_WRAP(ret);
    }

    if (auto err = n.Resize(mbedtls_mpi_size(&mpiN)); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto err = e.Resize(mbedtls_mpi_size(&mpiE)); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto ret = mbedtls_mpi_write_binary(&mpiN, n.Get(), n.Size()); ret != 0) {
        return AOS_ERROR_WRAP(ret);
    }

    if (auto ret = mbedtls_mpi_write_binary(&mpiE, e.Get(), e.Size()); ret != 0) {
        return AOS_ERROR_WRAP(ret);
    }

    cert.mPublicKey.SetValue<RSAPublicKey>(n, e);

    return aos::ErrorEnum::eNone;
}

Error MbedTLSCryptoProvider::GetX509CertData(x509::Certificate& cert, const mbedtls_x509_crt* crt) const
{
    if (auto err = cert.mSubject.Resize(crt->subject_raw.len); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    (void)memcpy(cert.mSubject.Get(), crt->subject_raw.p, crt->subject_raw.len);

    if (auto err = cert.mIssuer.Resize(crt->issuer_raw.len); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    (void)memcpy(cert.mIssuer.Get(), crt->issuer_raw.p, crt->issuer_raw.len);

    if (auto err = cert.mSerial.Resize(crt->serial.len); !err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    (void)memcpy(cert.mSerial.Get(), crt->serial.p, crt->serial.len);

    Error err;

    aos::Tie(cert.mNotBefore, err) = ConvertTime(crt->valid_from);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    aos::Tie(cert.mNotAfter, err) = ConvertTime(crt->valid_to);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    if (auto rawErr = cert.mRaw.Resize(crt->raw.len); !rawErr.IsNone()) {
        return AOS_ERROR_WRAP(rawErr);
    }

    (void)memcpy(cert.mRaw.Get(), crt->raw.p, crt->raw.len);

    cert.mVersion = crt->version;
    cert.mIsCA    = mbedtls_x509_crt_get_ca_istrue(crt) > 0;

    cert.mKeyUsage.Reset();

    if (mbedtls_x509_crt_has_ext_type(crt, MBEDTLS_X509_EXT_KEY_USAGE) != 0) {
        cert.mKeyUsage.SetValue(static_cast<uint32_t>(crt->MBEDTLS_PRIVATE(key_usage)));
    }

    return ErrorEnum::eNone;
}

RetWithError<Time> MbedTLSCryptoProvider::ConvertTime(const mbedtls_x509_time& src)
{
    tm tmp;

    tmp.tm_year = src.year - 1900;
    tmp.tm_mon  = src.mon - 1;
    tmp.tm_mday = src.day;
    tmp.tm_hour = src.hour;
    tmp.tm_min  = src.min;
    tmp.tm_sec  = src.sec;

#if defined(__ZEPHYR__)
    auto seconds = timeutil_timegm(&tmp);
#else
    auto seconds = timegm(&tmp);
#endif
    if (seconds < 0) {
        return {Time(), AOS_ERROR_WRAP(errno)};
    }

    return Time::Unix(seconds, 0);
}

RetWithError<mbedtls_x509_time> MbedTLSCryptoProvider::ConvertTime(const Time& src)
{
    mbedtls_x509_time result;
    if (auto err = src.GetDate(&result.day, &result.mon, &result.year); !err.IsNone()) {
        return {{}, err};
    }

    if (auto err = src.GetTime(&result.hour, &result.min, &result.sec); !err.IsNone()) {
        return {{}, err};
    }

    return result;
}

Error MbedTLSCryptoProvider::GetX509CertSubjectAltNameURIs(x509::Certificate& cert, const mbedtls_x509_crt* crt) const
{
    for (const auto* san = &crt->subject_alt_names; san != nullptr; san = san->next) {
        if (san->buf.tag != (MBEDTLS_ASN1_CONTEXT_SPECIFIC | MBEDTLS_X509_SAN_UNIFORM_RESOURCE_IDENTIFIER)) {
            continue;
        }

        StaticString<cURLLen> uri;

        if (auto err = uri.Insert(uri.begin(), reinterpret_cast<const char*>(san->buf.p),
                reinterpret_cast<const char*>(san->buf.p) + san->buf.len);
            !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }

        if (auto err = cert.mSubjectURLs.PushBack(uri); !err.IsNone()) {
            return AOS_ERROR_WRAP(err);
        }
    }

    return ErrorEnum::eNone;
}

Error MbedTLSCryptoProvider::GetX509CertExtensions(x509::Certificate& cert, const mbedtls_x509_crt* crt) const
{
    mbedtls_asn1_buf buf = crt->v3_ext;

    if (buf.len == 0) {
        return ErrorEnum::eNone;
    }

    mbedtls_asn1_sequence extns;
    extns.next = nullptr;

    auto ret = mbedtls_asn1_get_sequence_of(
        &buf.p, buf.p + buf.len, &extns, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE);
    if (ret != 0) {
        return AOS_ERROR_WRAP(ret);
    }

    [[maybe_unused]] auto freeExtns = DeferRelease(extns.next, mbedtls_asn1_sequence_free);

    if (extns.buf.len == 0) {
        return ErrorEnum::eNone;
    }

    mbedtls_asn1_sequence* next = &extns;

    while (next != nullptr) {
        size_t tagLen {};

        auto err = mbedtls_asn1_get_tag(&(next->buf.p), next->buf.p + next->buf.len, &tagLen, MBEDTLS_ASN1_OID);
        if (err != 0) {
            return AOS_ERROR_WRAP(err);
        }

        if (auto parseErr = ParseX509Extension(next->buf, tagLen, cert); !parseErr.IsNone()) {
            return parseErr;
        }

        next = next->next;
    }

    return ErrorEnum::eNone;
}

void MbedTLSCryptoProvider::InitializeCSR(mbedtls_x509write_csr& csr, mbedtls_pk_context& pk) const
{
    mbedtls_x509write_csr_init(&csr);
    mbedtls_pk_init(&pk);

    mbedtls_x509write_csr_set_md_alg(&csr, MBEDTLS_MD_SHA256);
}

Error MbedTLSCryptoProvider::SetCSRProperties(
    mbedtls_x509write_csr& csr, mbedtls_pk_context& pk, const x509::CSR& templ)
{
    mbedtls_x509write_csr_set_key(&csr, &pk);

    StaticString<cCertSubjSize> subject;
    if (auto err = ASN1DecodeDN(templ.mSubject, subject); err != ErrorEnum::eNone) {
        return err;
    }

    if (auto ret = mbedtls_x509write_csr_set_subject_name(&csr, subject.CStr()); ret != 0) {
        return AOS_ERROR_WRAP(ret);
    }

    if (auto err = SetCSRAlternativeNames(csr, templ); err != ErrorEnum::eNone) {
        return err;
    }

    return SetCSRExtraExtensions(csr, templ);
}

Error MbedTLSCryptoProvider::SetCSRAlternativeNames(mbedtls_x509write_csr& csr, const x509::CSR& templ) const
{
    mbedtls_x509_san_list sanList[cAltDNSNamesCount] {};
    size_t                dnsNameCount = templ.mDNSNames.Size();

    if (templ.mDNSNames.IsEmpty()) {
        return ErrorEnum::eNone;
    }

    for (size_t i = 0; i < templ.mDNSNames.Size(); i++) {
        sanList[i].node.type                      = MBEDTLS_X509_SAN_DNS_NAME;
        sanList[i].node.san.unstructured_name.tag = MBEDTLS_ASN1_IA5_STRING;
        sanList[i].node.san.unstructured_name.len = templ.mDNSNames[i].Size();
        sanList[i].node.san.unstructured_name.p
            = reinterpret_cast<uint8_t*>(const_cast<char*>(templ.mDNSNames[i].Get())); // NOSONAR cpp:M23_090

        sanList[i].next = (i < dnsNameCount - 1) ? &sanList[i + 1] : nullptr;
    }

    return AOS_ERROR_WRAP(mbedtls_x509write_csr_set_subject_alternative_name(&csr, sanList));
}

Error MbedTLSCryptoProvider::SetCSRExtraExtensions(mbedtls_x509write_csr& csr, const x509::CSR& templ) const
{
    for (const auto& extension : templ.mExtraExtensions) {
        mbedtls_asn1_buf resOID = {};

        auto ret = mbedtls_oid_from_numeric_string(&resOID, extension.mID.Get(), extension.mID.Size());
        if (ret != 0) {
            return AOS_ERROR_WRAP(ret);
        }

        auto freeOID = DeferRelease(resOID.p, mbedtls_free);

        const uint8_t* value    = extension.mValue.Get();
        size_t         valueLen = extension.mValue.Size();

        ret = mbedtls_x509write_csr_set_extension(
            &csr, reinterpret_cast<const char*>(resOID.p), resOID.len, 0, value, valueLen);
        if (ret != 0) {
            return AOS_ERROR_WRAP(ret);
        }
    }

    return ErrorEnum::eNone;
}

Error MbedTLSCryptoProvider::WriteCSRPem(mbedtls_x509write_csr& csr, String& pemCSR) const
{
    (void)pemCSR.Resize(pemCSR.MaxSize());

    if (auto ret = mbedtls_x509write_csr_pem(
            &csr, reinterpret_cast<uint8_t*>(pemCSR.Get()), pemCSR.Size() + 1, nullptr, nullptr);
        ret != 0) {
        return AOS_ERROR_WRAP(ret);
    }

    (void)pemCSR.Resize(strlen(pemCSR.CStr())); // NOSONAR cpp:S5813 - mbedtls guarantees NUL-termination here

    return ErrorEnum::eNone;
}

RetWithError<KeyInfo> MbedTLSCryptoProvider::SetupOpaqueKey(mbedtls_pk_context& pk, const PrivateKeyItf& privKey) const
{
    auto statusAddKey = AosPsaAddKey(privKey);
    if (!statusAddKey.mError.IsNone()) {
        return statusAddKey;
    }

    if (auto ret = mbedtls_pk_setup_opaque(&pk, statusAddKey.mValue.mKeyID); ret != 0) {
        AosPsaRemoveKey(statusAddKey.mValue.mKeyID);

        return RetWithError<KeyInfo>(statusAddKey.mValue, AOS_ERROR_WRAP(ret));
    }

    return RetWithError<KeyInfo>(statusAddKey.mValue, ErrorEnum::eNone);
}

Error MbedTLSCryptoProvider::InitializeCertificate(mbedtls_x509write_cert& cert, mbedtls_pk_context& pk,
    mbedtls_ctr_drbg_context& ctr_drbg, mbedtls_entropy_context& entropy) const
{
    mbedtls_x509write_crt_init(&cert);
    mbedtls_pk_init(&pk);
    mbedtls_ctr_drbg_init(&ctr_drbg);
    mbedtls_entropy_init(&entropy);
    const char* pers = "cert_generation";

    mbedtls_x509write_crt_set_md_alg(&cert, MBEDTLS_MD_SHA256);

    return AOS_ERROR_WRAP(mbedtls_ctr_drbg_seed(
        &ctr_drbg, mbedtls_entropy_func, &entropy, reinterpret_cast<const unsigned char*>(pers), strlen(pers)));
}

Error MbedTLSCryptoProvider::SetCertificateProperties(mbedtls_x509write_cert& cert, mbedtls_pk_context& pk,
    mbedtls_ctr_drbg_context& ctrDrbg, const x509::Certificate& templ, const x509::Certificate& parent)
{
    mbedtls_x509write_crt_set_subject_key(&cert, &pk);
    mbedtls_x509write_crt_set_issuer_key(&cert, &pk);

    if (auto err = SetCertificateSerialNumber(cert, ctrDrbg, templ); err != ErrorEnum::eNone) {
        return err;
    }

    StaticString<cCertDNStringSize> subject;

    if (auto err = ASN1DecodeDN(templ.mSubject, subject); err != ErrorEnum::eNone) {
        return err;
    }

    if (auto ret = mbedtls_x509write_crt_set_subject_name(&cert, subject.CStr()); ret != 0) {
        return AOS_ERROR_WRAP(ret);
    }

    if (auto err = SetCertificateValidityPeriod(cert, templ); err != ErrorEnum::eNone) {
        return err;
    }

    StaticString<cCertDNStringSize> issuer;

    if (auto err = ASN1DecodeDN((!parent.mSubject.IsEmpty() ? parent.mSubject : templ.mIssuer), issuer);
        err != ErrorEnum::eNone) {
        return err;
    }

    if (auto ret = mbedtls_x509write_crt_set_issuer_name(&cert, issuer.CStr()); ret != 0) {
        return AOS_ERROR_WRAP(ret);
    }

    if (auto err = SetCertificateSubjectKeyIdentifier(cert, templ); err != ErrorEnum::eNone) {
        return err;
    }

    return SetCertificateAuthorityKeyIdentifier(cert, templ, parent);
}

Error MbedTLSCryptoProvider::WriteCertificatePem(mbedtls_x509write_cert& cert, String& pemCert) const
{
    (void)pemCert.Resize(pemCert.MaxSize());

    if (auto ret = mbedtls_x509write_crt_pem(
            &cert, reinterpret_cast<uint8_t*>(pemCert.Get()), pemCert.Size() + 1, mbedtls_ctr_drbg_random, nullptr);
        ret != 0) {
        return AOS_ERROR_WRAP(ret);
    }

    (void)pemCert.Resize(strlen(pemCert.CStr())); // NOSONAR cpp:S5813 - mbedtls guarantees NUL-termination here

    return ErrorEnum::eNone;
}

Error MbedTLSCryptoProvider::SetCertificateSerialNumber(
    mbedtls_x509write_cert& cert, mbedtls_ctr_drbg_context& ctrDrbg, const x509::Certificate& templ) const
{
    if (templ.mSerial.IsEmpty()) {
        mbedtls_mpi serial;
        mbedtls_mpi_init(&serial);

        [[maybe_unused]] auto freeSerial = DeferRelease(&serial, mbedtls_mpi_free);

        if (auto ret
            = mbedtls_mpi_fill_random(&serial, MBEDTLS_X509_RFC5280_MAX_SERIAL_LEN, mbedtls_ctr_drbg_random, &ctrDrbg);
            ret != 0) {
            return AOS_ERROR_WRAP(ret);
        }

        if (auto ret = mbedtls_mpi_shift_r(&serial, 1); ret != 0) {
            return AOS_ERROR_WRAP(ret);
        }

        return AOS_ERROR_WRAP(mbedtls_x509write_crt_set_serial(&cert, &serial));
    }

    return AOS_ERROR_WRAP(mbedtls_x509write_crt_set_serial_raw(
        &cert, const_cast<x509::Certificate&>(templ).mSerial.Get(), templ.mSerial.Size())); // NOSONAR cpp:M23_090
}

Error MbedTLSCryptoProvider::SetCertificateSubjectKeyIdentifier(
    mbedtls_x509write_cert& cert, const x509::Certificate& templ) const
{
    if (templ.mSubjectKeyID.IsEmpty()) {
        return AOS_ERROR_WRAP(mbedtls_x509write_crt_set_subject_key_identifier(&cert));
    }

    return AOS_ERROR_WRAP(mbedtls_x509write_crt_set_extension(&cert, MBEDTLS_OID_SUBJECT_KEY_IDENTIFIER,
        MBEDTLS_OID_SIZE(MBEDTLS_OID_SUBJECT_KEY_IDENTIFIER), 0, templ.mSubjectKeyID.Get(),
        templ.mSubjectKeyID.Size()));
}

Error MbedTLSCryptoProvider::SetCertificateAuthorityKeyIdentifier(
    mbedtls_x509write_cert& cert, const x509::Certificate& templ, const x509::Certificate& parent) const
{
    if (!parent.mSubjectKeyID.IsEmpty()) {
        return AOS_ERROR_WRAP(mbedtls_x509write_crt_set_extension(&cert, MBEDTLS_OID_AUTHORITY_KEY_IDENTIFIER,
            MBEDTLS_OID_SIZE(MBEDTLS_OID_AUTHORITY_KEY_IDENTIFIER), 0, parent.mSubjectKeyID.Get(),
            parent.mSubjectKeyID.Size()));
    }

    if (templ.mAuthorityKeyID.IsEmpty()) {
        return AOS_ERROR_WRAP(mbedtls_x509write_crt_set_authority_key_identifier(&cert));
    }

    return AOS_ERROR_WRAP(mbedtls_x509write_crt_set_extension(&cert, MBEDTLS_OID_AUTHORITY_KEY_IDENTIFIER,
        MBEDTLS_OID_SIZE(MBEDTLS_OID_AUTHORITY_KEY_IDENTIFIER), 0, templ.mAuthorityKeyID.Get(),
        templ.mAuthorityKeyID.Size()));
}

Error MbedTLSCryptoProvider::SetCertificateValidityPeriod(
    mbedtls_x509write_cert& cert, const x509::Certificate& templ) const
{
    if (templ.mNotBefore.IsZero() || templ.mNotAfter.IsZero()) {
        return ErrorEnum::eInvalidArgument;
    }

    StaticString<cTimeStrLen> notBefore;
    StaticString<cTimeStrLen> notAfter;
    Error                     err;
    Tie(notBefore, err) = asn1::ConvertTimeToASN1Str(templ.mNotBefore);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    Tie(notAfter, err) = asn1::ConvertTimeToASN1Str(templ.mNotAfter);
    if (!err.IsNone()) {
        return AOS_ERROR_WRAP(err);
    }

    // MbedTLS does not support UTC time format
    (void)notBefore.RightTrim("Z");
    (void)notAfter.RightTrim("Z");

    return AOS_ERROR_WRAP(mbedtls_x509write_crt_set_validity(&cert, notBefore.Get(), notAfter.Get()));
}

} // namespace aos::crypto
