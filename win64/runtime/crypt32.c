// crypt32.dll: the certificate functions a DTLS / TLS endpoint with its own self-signed certificate needs (first used
// by PlayFab Party, PartyWin.dll, which makes one per device and gives peers its SHA-256 fingerprint), on OpenSSL.
//   CryptEncodeObjectEx      X509_NAME / X509_UNICODE_NAME (a CERT_NAME_INFO -> DER)
//   CertCreateSelfSignCertificate   a new key (RSA 2048, or EC P-256 / P-384 for an ECDSA signature algorithm), a
//                            self-signed certificate with the given name, validity and extensions
//   CertOpenStore / CertAddStoreToCollection / CertFindCertificateInStore / CertCloseStore: memory, collection and
//                            (empty) system stores
//   CertVerifyTimeValidity, CryptHashCertificate2, CertFreeCertificateContext
// A CERT_CONTEXT and its CERT_INFO live in guest memory in Windows' layout; the X509 and its private key stay
// native, found again by the context's address (rt_cert_native, for Schannel's credentials).
// Built without OpenSSL (RT_OPENSSL undefined), every function fails cleanly (NTE_NOT_SUPPORTED).
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#include <strings.h>
#include "rt.h"

#define CRYPT_E_NOT_FOUND 0x80092004u
#define CRYPT_E_BAD_ENCODE 0x80092002u
#define NTE_NOT_SUPPORTED 0x80090029u
#define NTE_BAD_ALGID 0x80090008u
#define ERROR_MORE_DATA_ 234u

// RT_NET_TRACE=1: log each call
static int trace_enabled = -1;
#define TRACE(...)                                                                                                     \
    do {                                                                                                               \
        if (trace_enabled < 0)                                                                                         \
            trace_enabled = getenv("RT_NET_TRACE") != NULL;                                                            \
        if (trace_enabled)                                                                                             \
            rt_log(__VA_ARGS__);                                                                                       \
    } while (0)

#ifdef RT_OPENSSL
#include <openssl/evp.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <openssl/rand.h>
#include <openssl/ec.h>

// A FILETIME counts 100 ns ticks from 1601
#define SECONDS_FROM_1601_TO_1970 11644473600ull
#define FILETIME_TICKS_PER_SECOND 10000000ull

// A blob (CRYPT_INTEGER_BLOB, CERT_NAME_BLOB, CRYPT_HASH_BLOB, CRYPT_BIT_BLOB...) starts { cbData +0, pbData +8 }
#define BLOB_cbData 0
#define BLOB_pbData 8

#define X509_ASN_ENCODING 0x00000001
#define PKCS_7_ASN_ENCODING 0x00010000

#define CERT_CONTEXT_dwCertEncodingType 0
#define CERT_CONTEXT_pbCertEncoded 8
#define CERT_CONTEXT_cbCertEncoded 16
#define CERT_CONTEXT_pCertInfo 24
#define CERT_CONTEXT_hCertStore 32
#define CERT_CONTEXT_SIZE 40

// CERT_INFO (the issuer's and subject's unique ids, +144 and +168, stay empty)
#define CERT_INFO_dwVersion 0
#define CERT_INFO_SerialNumber 8
#define CERT_INFO_SignatureAlgorithm_pszObjId 24
#define CERT_INFO_Issuer 48
#define CERT_INFO_NotBefore 64
#define CERT_INFO_NotAfter 72
#define CERT_INFO_Subject 80
#define CERT_INFO_SubjectPublicKeyInfo_Algorithm_pszObjId 96
#define CERT_INFO_SubjectPublicKeyInfo_Algorithm_Parameters 104
#define CERT_INFO_SubjectPublicKeyInfo_PublicKey 120
#define CERT_INFO_cExtension 192
#define CERT_INFO_rgExtension 200
#define CERT_INFO_SIZE 208

// CERT_EXTENSIONS { cExtension +0, rgExtension +8 } of CERT_EXTENSION
#define CERT_EXTENSIONS_cExtension 0
#define CERT_EXTENSIONS_rgExtension 8
#define CERT_EXTENSION_pszObjId 0
#define CERT_EXTENSION_fCritical 8
#define CERT_EXTENSION_Value 16
#define CERT_EXTENSION_SIZE 32ull

// CERT_NAME_INFO -> CERT_RDN -> CERT_RDN_ATTR
#define CERT_NAME_INFO_cRDN 0
#define CERT_NAME_INFO_rgRDN 8
#define CERT_RDN_cRDNAttr 0
#define CERT_RDN_rgRDNAttr 8
#define CERT_RDN_SIZE 16ull
#define CERT_RDN_ATTR_pszObjId 0
#define CERT_RDN_ATTR_dwValueType 8
#define CERT_RDN_ATTR_Value 16
#define CERT_RDN_ATTR_SIZE 32ull

#define CERT_RDN_ANY_TYPE 0
#define CERT_RDN_NUMERIC_STRING 3
#define CERT_RDN_PRINTABLE_STRING 4
#define CERT_RDN_IA5_STRING 7
#define CERT_RDN_UNIVERSAL_STRING 11
#define CERT_RDN_BMP_STRING 12
#define CERT_RDN_UTF8_STRING 13

// CryptEncodeObjectEx's structure types (Windows calls them X509_NAME and X509_UNICODE_NAME; OpenSSL has the
// first name for its own type)
#define STRUCT_TYPE_X509_NAME 7
#define STRUCT_TYPE_X509_UNICODE_NAME 20
#define CRYPT_ENCODE_ALLOC_FLAG 0x8000

#define SYSTEMTIME_wYear 0
#define SYSTEMTIME_wMonth 2
#define SYSTEMTIME_wDay 6
#define SYSTEMTIME_wHour 8
#define SYSTEMTIME_wMinute 10
#define SYSTEMTIME_wSecond 12

#define szOID_RSA_SHA1RSA "1.2.840.113549.1.1.5"
#define szOID_RSA_SHA256RSA "1.2.840.113549.1.1.11"
#define szOID_RSA_SHA384RSA "1.2.840.113549.1.1.12"
#define szOID_RSA_SHA512RSA "1.2.840.113549.1.1.13"
#define szOID_ECDSA_SPECIFIED "1.2.840.10045.4.3"   // the prefix of every ECDSA-with-SHA-2 algorithm
#define szOID_ECDSA_SHA384 "1.2.840.10045.4.3.3"
#define szOID_ECDSA_SHA512 "1.2.840.10045.4.3.4"

#define CERT_STORE_PROV_MEMORY 2
#define CERT_STORE_PROV_COLLECTION 11
#define CERT_FIND_ANY 0
#define CERT_FIND_SHA1_HASH 0x10000

#define MAX_SERIAL_BYTES 64
#define MAX_HASH_BYTES 64
#define MAX_CERTS_SEARCHED 256

// ---------------- certificates ----------------
typedef struct Cert {
    uint64_t context;
    X509 *x509;
    EVP_PKEY *key;
    struct Cert *next;
} Cert;

enum { STORE_MEMORY = 0, STORE_COLLECTION = 1 };

typedef struct Store {
    int kind;
    Cert **certs;
    int count;
    int capacity;
    struct Store **siblings;
    int sibling_count;
} Store;

static Cert *known_certs;
static pthread_mutex_t known_certs_lock = PTHREAD_MUTEX_INITIALIZER;

static Cert *cert_of_context(uint64_t context) {
    pthread_mutex_lock(&known_certs_lock);
    Cert *cert = known_certs;
    while (cert && cert->context != context)
        cert = cert->next;
    pthread_mutex_unlock(&known_certs_lock);
    return cert;
}

// the native certificate and key behind a CERT_CONTEXT (returns 0 if it isn't one of ours)
int rt_cert_native(uint64_t context, void **x509, void **key) {
    Cert *cert = cert_of_context(context);
    if (!cert)
        return 0;
    if (x509)
        *x509 = cert->x509;
    if (key)
        *key = cert->key;
    return 1;
}

static uint64_t make_context(X509 *x509, EVP_PKEY *key, uint64_t store);

// a guest CERT_CONTEXT for a native certificate (a TLS peer's): takes its own reference
uint64_t rt_cert_from_x509(void *x509) {
    if (!x509)
        return 0;
    X509_up_ref((X509 *)x509);
    return make_context((X509 *)x509, NULL, 0);
}

static uint64_t guest_copy(const void *bytes, size_t size) {
    uint8_t *copy = malloc(size ? size : 1);
    if (size)
        memcpy(copy, bytes, size);
    return G(copy);
}

static uint64_t guest_copy_string(const char *text) {
    return guest_copy(text, strlen(text) + 1);
}

static uint64_t filetime_of_asn1(const ASN1_TIME *asn1_time) {
    struct tm tm;
    memset(&tm, 0, sizeof tm);
    if (!ASN1_TIME_to_tm(asn1_time, &tm))
        return 0;
    return ((uint64_t)timegm(&tm) + SECONDS_FROM_1601_TO_1970) * FILETIME_TICKS_PER_SECOND;
}

static void write_blob(uint64_t blob, const void *bytes, size_t size) {
    wr32(blob + BLOB_cbData, (uint32_t)size);
    wr64(blob + BLOB_pbData, guest_copy(bytes, size));
}

// an object identifier as dotted numbers
static void oid_text(const ASN1_OBJECT *object, char *out, int out_size) {
    OBJ_obj2txt(out, out_size, object, 1);
}

// A CERT_CONTEXT and its CERT_INFO in guest memory for a native certificate, which is remembered with its key.
static uint64_t make_context(X509 *x509, EVP_PKEY *key, uint64_t store) {
    uint8_t *der = NULL;
    int der_size = i2d_X509(x509, &der);
    if (der_size <= 0)
        return 0;
    uint64_t info = G(calloc(1, CERT_INFO_SIZE));
    uint64_t context = G(calloc(1, CERT_CONTEXT_SIZE));
    wr32(context + CERT_CONTEXT_dwCertEncodingType, X509_ASN_ENCODING | PKCS_7_ASN_ENCODING);
    wr64(context + CERT_CONTEXT_pbCertEncoded, guest_copy(der, (size_t)der_size));
    wr32(context + CERT_CONTEXT_cbCertEncoded, (uint32_t)der_size);
    wr64(context + CERT_CONTEXT_pCertInfo, info);
    wr64(context + CERT_CONTEXT_hCertStore, store);
    OPENSSL_free(der);
    wr32(info + CERT_INFO_dwVersion, (uint32_t)X509_get_version(x509));
    const ASN1_INTEGER *serial = X509_get0_serialNumber(x509);
    uint8_t serial_little_endian[MAX_SERIAL_BYTES];
    int serial_size = serial->length < MAX_SERIAL_BYTES ? serial->length : MAX_SERIAL_BYTES;
    // CRYPT_INTEGER_BLOB is little-endian
    for (int i = 0; i < serial_size; i++)
        serial_little_endian[i] = serial->data[serial_size - 1 - i];
    write_blob(info + CERT_INFO_SerialNumber, serial_little_endian, (size_t)serial_size);
    char oid[128];
    const X509_ALGOR *signature_algorithm = NULL;
    X509_get0_signature(NULL, &signature_algorithm, x509);
    const ASN1_OBJECT *signature_oid = NULL;
    X509_ALGOR_get0(&signature_oid, NULL, NULL, signature_algorithm);
    oid_text(signature_oid, oid, sizeof oid);
    wr64(info + CERT_INFO_SignatureAlgorithm_pszObjId, guest_copy_string(oid));
    uint8_t *name_der = NULL;
    int name_size = i2d_X509_NAME(X509_get_issuer_name(x509), &name_der);
    write_blob(info + CERT_INFO_Issuer, name_der, (size_t)name_size);
    OPENSSL_free(name_der);
    wr64(info + CERT_INFO_NotBefore, filetime_of_asn1(X509_get0_notBefore(x509)));
    wr64(info + CERT_INFO_NotAfter, filetime_of_asn1(X509_get0_notAfter(x509)));
    name_der = NULL;
    name_size = i2d_X509_NAME(X509_get_subject_name(x509), &name_der);
    write_blob(info + CERT_INFO_Subject, name_der, (size_t)name_size);
    OPENSSL_free(name_der);
    X509_PUBKEY *public_key = X509_get_X509_PUBKEY(x509);
    ASN1_OBJECT *key_oid = NULL;
    const unsigned char *key_bits = NULL;
    int key_size = 0;
    X509_ALGOR *key_algorithm = NULL;
    if (X509_PUBKEY_get0_param(&key_oid, &key_bits, &key_size, &key_algorithm, public_key)) {
        oid_text(key_oid, oid, sizeof oid);
        wr64(info + CERT_INFO_SubjectPublicKeyInfo_Algorithm_pszObjId, guest_copy_string(oid));
        int parameter_type;
        const void *parameter;
        X509_ALGOR_get0(NULL, &parameter_type, &parameter, key_algorithm);
        if (parameter_type == V_ASN1_OBJECT) {
            // an EC key's curve
            uint8_t *parameter_der = NULL;
            int parameter_size = i2d_ASN1_OBJECT((ASN1_OBJECT *)parameter, &parameter_der);
            write_blob(info + CERT_INFO_SubjectPublicKeyInfo_Algorithm_Parameters, parameter_der,
                       (size_t)parameter_size);
            OPENSSL_free(parameter_der);
        }
        write_blob(info + CERT_INFO_SubjectPublicKeyInfo_PublicKey, key_bits, (size_t)key_size);
    }
    int extension_count = X509_get_ext_count(x509);
    if (extension_count) {
        uint64_t extensions = G(calloc((size_t)extension_count, CERT_EXTENSION_SIZE));
        for (int i = 0; i < extension_count; i++) {
            X509_EXTENSION *extension = X509_get_ext(x509, i);
            oid_text(X509_EXTENSION_get_object(extension), oid, sizeof oid);
            wr64(extensions + CERT_EXTENSION_SIZE * i + CERT_EXTENSION_pszObjId, guest_copy_string(oid));
            wr32(extensions + CERT_EXTENSION_SIZE * i + CERT_EXTENSION_fCritical,
                 (uint32_t)X509_EXTENSION_get_critical(extension));
            const ASN1_OCTET_STRING *value = X509_EXTENSION_get_data(extension);
            write_blob(extensions + CERT_EXTENSION_SIZE * i + CERT_EXTENSION_Value, ASN1_STRING_get0_data(value),
                       (size_t)ASN1_STRING_length(value));
        }
        wr32(info + CERT_INFO_cExtension, (uint32_t)extension_count);
        wr64(info + CERT_INFO_rgExtension, extensions);
    }
    Cert *cert = calloc(1, sizeof *cert);
    cert->context = context;
    cert->x509 = x509;
    cert->key = key;
    pthread_mutex_lock(&known_certs_lock);
    cert->next = known_certs;
    known_certs = cert;
    pthread_mutex_unlock(&known_certs_lock);
    return context;
}

// ---------------- CryptEncodeObjectEx ----------------
// An OpenSSL name from a CERT_NAME_INFO. For the string types Windows treats as Unicode (UTF8, BMP, UNIVERSAL, and
// every type under X509_UNICODE_NAME) the value is UTF-16.
static X509_NAME *name_from_info(uint64_t info, int unicode) {
    X509_NAME *name = X509_NAME_new();
    uint32_t rdn_count = rd32(info + CERT_NAME_INFO_cRDN);
    uint64_t rdns = rd64(info + CERT_NAME_INFO_rgRDN);
    for (uint32_t i = 0; i < rdn_count; i++) {
        uint32_t attribute_count = rd32(rdns + CERT_RDN_SIZE * i + CERT_RDN_cRDNAttr);
        uint64_t attributes = rd64(rdns + CERT_RDN_SIZE * i + CERT_RDN_rgRDNAttr);
        for (uint32_t k = 0; k < attribute_count; k++) {
            uint64_t attribute = attributes + CERT_RDN_ATTR_SIZE * k;
            const char *oid = PTR(rd64(attribute + CERT_RDN_ATTR_pszObjId));
            uint32_t type = rd32(attribute + CERT_RDN_ATTR_dwValueType);
            uint32_t value_size = rd32(attribute + CERT_RDN_ATTR_Value + BLOB_cbData);
            uint64_t value = rd64(attribute + CERT_RDN_ATTR_Value + BLOB_pbData);
            ASN1_OBJECT *object = OBJ_txt2obj(oid, 1);
            if (!object) {
                X509_NAME_free(name);
                return NULL;
            }
            // the attributes of one RDN after its first join the first one's set
            int added;
            if (unicode || type == CERT_RDN_UTF8_STRING || type == CERT_RDN_BMP_STRING ||
                type == CERT_RDN_UNIVERSAL_STRING || type == CERT_RDN_ANY_TYPE) {
                uint32_t character_count = value_size / 2;
                uint16_t *wide = calloc(character_count + 1, 2);
                memcpy(wide, PTR(value), 2ull * character_count);
                char *utf8 = w16_to_utf8(wide);
                free(wide);
                added = X509_NAME_add_entry_by_OBJ(name, object, MBSTRING_UTF8, (const unsigned char *)utf8, -1, -1,
                                                   k ? 1 : 0);
                free(utf8);
            } else {
                int string_type = type == CERT_RDN_PRINTABLE_STRING ? V_ASN1_PRINTABLESTRING
                                  : type == CERT_RDN_IA5_STRING     ? V_ASN1_IA5STRING
                                  : type == CERT_RDN_NUMERIC_STRING ? V_ASN1_NUMERICSTRING
                                                                    : MBSTRING_ASC;
                added =
                    X509_NAME_add_entry_by_OBJ(name, object, string_type, PTR(value), (int)value_size, -1, k ? 1 : 0);
            }
            ASN1_OBJECT_free(object);
            if (!added) {
                X509_NAME_free(name);
                return NULL;
            }
        }
    }
    return name;
}

// the encoded result: CRYPT_ENCODE_ALLOC_FLAG allocates it (LocalFree releases it); otherwise the usual size query /
// copy with ERROR_MORE_DATA
static int return_encoded(CPU *c, const uint8_t *encoded, int size, uint32_t flags, uint64_t out, uint64_t size_inout) {
    if (flags & CRYPT_ENCODE_ALLOC_FLAG) {
        if (out)
            wr64(out, guest_copy(encoded, (size_t)size));
        if (size_inout)
            wr32(size_inout, (uint32_t)size);
        return 1;
    }
    if (!out) {
        wr32(size_inout, (uint32_t)size);
        return 1;
    }
    if (rd32(size_inout) < (uint32_t)size) {
        wr32(size_inout, (uint32_t)size);
        set_last_error(ERROR_MORE_DATA_);
        return 0;
    }
    memcpy(PTR(out), encoded, (size_t)size);
    wr32(size_inout, (uint32_t)size);
    return 1;
}

// CryptEncodeObjectEx(encoding, structType, info, flags, encodePara, *encoded, *cbEncoded)
void I_crypt32_dll_CryptEncodeObjectEx(CPU *c) {
    // the structure type: a number, or (above 0xFFFF) a pointer to an OID string
    uint64_t type = A1;
    uint64_t info = A2;
    uint32_t flags = (uint32_t)A3;
    uint64_t out = AN(5);
    uint64_t size_inout = AN(6);
    if (type == STRUCT_TYPE_X509_NAME || type == STRUCT_TYPE_X509_UNICODE_NAME) {
        X509_NAME *name = name_from_info(info, type == STRUCT_TYPE_X509_UNICODE_NAME);
        if (!name) {
            set_last_error(CRYPT_E_BAD_ENCODE);
            RET(0);
            return;
        }
        uint8_t *der = NULL;
        int der_size = i2d_X509_NAME(name, &der);
        X509_NAME_free(name);
        if (der_size <= 0) {
            set_last_error(CRYPT_E_BAD_ENCODE);
            RET(0);
            return;
        }
        TRACE("[crypt32] CryptEncodeObjectEx(X509_NAME) -> %d bytes\n", der_size);
        int returned = return_encoded(c, der, der_size, flags, out, size_inout);
        OPENSSL_free(der);
        RET(returned);
        return;
    }
    rt_log("[crypt32] CryptEncodeObjectEx: structure %s not supported\n",
           type >> 16 ? (const char *)PTR(type) : "(numbered)");
    if (!(type >> 16))
        rt_log("[crypt32]   structure number %llu\n", (unsigned long long)type);
    set_last_error(CRYPT_E_BAD_ENCODE);
    RET(0);
}

// ---------------- CertCreateSelfSignCertificate ----------------
// Unix seconds of a SYSTEMTIME { year, month, weekday, day, hour, minute, second, ms }
static int64_t systemtime_unix(uint64_t systemtime) {
    struct tm tm;
    memset(&tm, 0, sizeof tm);
    tm.tm_year = rd16(systemtime + SYSTEMTIME_wYear) - 1900;
    tm.tm_mon = rd16(systemtime + SYSTEMTIME_wMonth) - 1;
    tm.tm_mday = rd16(systemtime + SYSTEMTIME_wDay);
    tm.tm_hour = rd16(systemtime + SYSTEMTIME_wHour);
    tm.tm_min = rd16(systemtime + SYSTEMTIME_wMinute);
    tm.tm_sec = rd16(systemtime + SYSTEMTIME_wSecond);
    return (int64_t)timegm(&tm);
}

static Store *store_new(int kind) {
    Store *store = calloc(1, sizeof *store);
    store->kind = kind;
    return store;
}

static void store_add(Store *store, Cert *cert) {
    if (store->count == store->capacity) {
        store->capacity = store->capacity ? store->capacity * 2 : 8;
        store->certs = realloc(store->certs, (size_t)store->capacity * sizeof *store->certs);
    }
    store->certs[store->count++] = cert;
}

// CertCreateSelfSignCertificate(key, CERT_NAME_BLOB *subject, flags, keyProvInfo, CRYPT_ALGORITHM_IDENTIFIER *sigAlg,
//                               SYSTEMTIME *start, SYSTEMTIME *end, CERT_EXTENSIONS *)
void I_crypt32_dll_CertCreateSelfSignCertificate(CPU *c) {
    uint64_t existing_key = A0;
    uint64_t subject = A1;
    uint64_t algorithm = AN(4);
    uint64_t start = AN(5);
    uint64_t end = AN(6);
    uint64_t extensions = AN(7);
    if (existing_key)
        rt_log("[crypt32] CertCreateSelfSignCertificate: an existing key isn't supported; making a new one\n");
    // CRYPT_ALGORITHM_IDENTIFIER starts with pszObjId
    const char *signature_oid = algorithm && rd64(algorithm) ? (const char *)PTR(rd64(algorithm)) : szOID_RSA_SHA256RSA;
    int ecdsa = !strncmp(signature_oid, szOID_ECDSA_SPECIFIED, sizeof szOID_ECDSA_SPECIFIED - 1);
    int ecdsa_sha384 = !strcmp(signature_oid, szOID_ECDSA_SHA384);
    const EVP_MD *digest =
        !strcmp(signature_oid, szOID_ECDSA_SHA384) || !strcmp(signature_oid, szOID_RSA_SHA384RSA)   ? EVP_sha384()
        : !strcmp(signature_oid, szOID_ECDSA_SHA512) || !strcmp(signature_oid, szOID_RSA_SHA512RSA) ? EVP_sha512()
        : !strcmp(signature_oid, szOID_RSA_SHA1RSA)                                                 ? EVP_sha1()
                                                                                                    : EVP_sha256();
    EVP_PKEY *key = ecdsa ? EVP_EC_gen(ecdsa_sha384 ? "P-384" : "P-256") : EVP_RSA_gen(2048);
    if (!key) {
        rt_log("[crypt32] key generation failed\n");
        set_last_error(NTE_BAD_ALGID);
        RET(0);
        return;
    }
    X509 *x509 = X509_new();
    X509_set_version(x509, 2);
    uint8_t serial[16];
    RAND_bytes(serial, sizeof serial);
    serial[0] &= 0x7f;   // a serial number is positive
    BIGNUM *serial_number = BN_bin2bn(serial, sizeof serial, NULL);
    BN_to_ASN1_INTEGER(serial_number, X509_get_serialNumber(x509));
    BN_free(serial_number);
    X509_NAME *name = NULL;
    if (subject && rd32(subject + BLOB_cbData)) {
        const unsigned char *subject_der = PTR(rd64(subject + BLOB_pbData));
        name = d2i_X509_NAME(NULL, &subject_der, rd32(subject + BLOB_cbData));
    }
    if (!name)
        name = X509_NAME_new();
    X509_set_subject_name(x509, name);
    X509_set_issuer_name(x509, name);
    X509_NAME_free(name);
    // valid from now, for a year, unless the caller says otherwise
    int64_t not_before = start ? systemtime_unix(start) : (int64_t)time(NULL);
    int64_t not_after = end ? systemtime_unix(end) : not_before + 365 * 86400;
    ASN1_TIME_set(X509_getm_notBefore(x509), (time_t)not_before);
    ASN1_TIME_set(X509_getm_notAfter(x509), (time_t)not_after);
    X509_set_pubkey(x509, key);
    if (extensions) {
        uint32_t extension_count = rd32(extensions + CERT_EXTENSIONS_cExtension);
        uint64_t first_extension = rd64(extensions + CERT_EXTENSIONS_rgExtension);
        for (uint32_t i = 0; i < extension_count; i++) {
            uint64_t extension = first_extension + CERT_EXTENSION_SIZE * i;
            ASN1_OBJECT *object = OBJ_txt2obj(PTR(rd64(extension + CERT_EXTENSION_pszObjId)), 1);
            ASN1_OCTET_STRING *value = ASN1_OCTET_STRING_new();
            ASN1_OCTET_STRING_set(value, PTR(rd64(extension + CERT_EXTENSION_Value + BLOB_pbData)),
                                  (int)rd32(extension + CERT_EXTENSION_Value + BLOB_cbData));
            X509_EXTENSION *native_extension =
                object
                    ? X509_EXTENSION_create_by_OBJ(NULL, object, (int)rd32(extension + CERT_EXTENSION_fCritical), value)
                    : NULL;
            if (native_extension) {
                X509_add_ext(x509, native_extension, -1);
                X509_EXTENSION_free(native_extension);
            }
            ASN1_OBJECT_free(object);
            ASN1_OCTET_STRING_free(value);
        }
    }
    if (!X509_sign(x509, key, digest)) {
        rt_log("[crypt32] signing failed\n");
        X509_free(x509);
        EVP_PKEY_free(key);
        set_last_error(NTE_BAD_ALGID);
        RET(0);
        return;
    }
    Store *store = store_new(STORE_MEMORY);
    uint64_t context = make_context(x509, key, G(store));
    store_add(store, cert_of_context(context));
    char subject_text[256];
    X509_NAME_oneline(X509_get_subject_name(x509), subject_text, sizeof subject_text);
    TRACE("[crypt32] CertCreateSelfSignCertificate(%s, %s, %s) -> %llx\n", subject_text, signature_oid,
          ecdsa ? (ecdsa_sha384 ? "P-384" : "P-256") : "RSA 2048", (unsigned long long)context);
    RET(context);
}

// kept: Schannel credentials may still use it
void I_crypt32_dll_CertFreeCertificateContext(CPU *c) {
    RET(1);
}

// CertDuplicateCertificateContext(ctx): the same context (never freed)
void I_crypt32_dll_CertDuplicateCertificateContext(CPU *c) {
    RET(A0);
}

// ---------------- stores ----------------
// CertOpenStore(provider, encoding, prov, flags, para): MEMORY and COLLECTION; system stores open empty.
// The provider is a number, or (above 0xFFFF) a pointer to its name.
void I_crypt32_dll_CertOpenStore(CPU *c) {
    uint64_t provider = A0;
    int kind = provider == CERT_STORE_PROV_COLLECTION ? STORE_COLLECTION : STORE_MEMORY;
    if (provider >> 16) {
        TRACE("[crypt32] CertOpenStore(%s): an empty store\n", (const char *)PTR(provider));
    } else if (provider != CERT_STORE_PROV_MEMORY && provider != CERT_STORE_PROV_COLLECTION) {
        TRACE("[crypt32] CertOpenStore(provider %llu): an empty store\n", (unsigned long long)provider);
    }
    RET(G(store_new(kind)));
}

// CertAddStoreToCollection(collection, sibling, flags, priority)
void I_crypt32_dll_CertAddStoreToCollection(CPU *c) {
    Store *collection = PTR(A0);
    Store *sibling = PTR(A1);
    if (!collection || !sibling) {
        RET(0);
        return;
    }
    collection->siblings =
        realloc(collection->siblings, (size_t)(collection->sibling_count + 1) * sizeof *collection->siblings);
    collection->siblings[collection->sibling_count++] = sibling;
    RET(1);
}

void I_crypt32_dll_CertCloseStore(CPU *c) {
    RET(1);
}

// CertAddCertificateContextToStore(store, ctx, disposition, *added)
void I_crypt32_dll_CertAddCertificateContextToStore(CPU *c) {
    Store *store = PTR(A0);
    Cert *cert = cert_of_context(A1);
    if (!store || !cert) {
        set_last_error(CRYPT_E_NOT_FOUND);
        RET(0);
        return;
    }
    store_add(store, cert);
    if (A3)
        wr64(A3, A1);
    RET(1);
}

// The certificates of a store and of its siblings, up to `capacity` of them, appended to `out` (*count of them so far)
static void collect(Store *store, Cert **out, int *count, int capacity) {
    for (int i = 0; i < store->count && *count < capacity; i++)
        out[(*count)++] = store->certs[i];
    for (int i = 0; i < store->sibling_count; i++)
        collect(store->siblings[i], out, count, capacity);
}

// Hashes `size` bytes with the algorithm of that (CNG) name; returns 0 for an unknown algorithm.
static int hash_der(const char *algorithm, const uint8_t *bytes, size_t size, uint8_t *hash, unsigned *hash_size) {
    const EVP_MD *digest = !strcasecmp(algorithm, "SHA1")     ? EVP_sha1()
                           : !strcasecmp(algorithm, "SHA256") ? EVP_sha256()
                           : !strcasecmp(algorithm, "SHA384") ? EVP_sha384()
                           : !strcasecmp(algorithm, "SHA512") ? EVP_sha512()
                           : !strcasecmp(algorithm, "MD5")    ? EVP_md5()
                                                              : NULL;
    return digest && EVP_Digest(bytes, size, hash, hash_size, digest, NULL);
}

// CertFindCertificateInStore(store, encoding, findFlags, findType, para, prev): CERT_FIND_ANY and
// CERT_FIND_SHA1_HASH (para: a CRYPT_HASH_BLOB); the next match after prev
void I_crypt32_dll_CertFindCertificateInStore(CPU *c) {
    Store *store = PTR(A0);
    uint32_t find_type = (uint32_t)A3;
    uint64_t find_para = AN(4);
    uint64_t previous = AN(5);
    Cert *all[MAX_CERTS_SEARCHED];
    int count = 0;
    if (store)
        collect(store, all, &count, MAX_CERTS_SEARCHED);
    int i = 0;
    if (previous) {
        while (i < count && all[i]->context != previous)
            i++;
        i++;
    }
    for (; i < count; i++) {
        Cert *cert = all[i];
        if (find_type == CERT_FIND_ANY) {
            RET(cert->context);
            return;
        }
        if (find_type == CERT_FIND_SHA1_HASH && find_para) {
            uint8_t hash[MAX_HASH_BYTES];
            unsigned hash_size = 0;
            if (hash_der("SHA1", PTR(rd64(cert->context + CERT_CONTEXT_pbCertEncoded)),
                         rd32(cert->context + CERT_CONTEXT_cbCertEncoded), hash, &hash_size) &&
                rd32(find_para + BLOB_cbData) == hash_size &&
                !memcmp(PTR(rd64(find_para + BLOB_pbData)), hash, hash_size)) {
                RET(cert->context);
                return;
            }
            continue;
        }
        static int times_logged;
        if (times_logged++ < 4)
            rt_log("[crypt32] CertFindCertificateInStore: find type 0x%x not supported\n", find_type);
        break;
    }
    set_last_error(CRYPT_E_NOT_FOUND);
    RET(0);
}

// CertVerifyTimeValidity(FILETIME *time or NULL (now), CERT_INFO *): -1 before NotBefore, 1 after NotAfter, 0 valid
void I_crypt32_dll_CertVerifyTimeValidity(CPU *c) {
    uint64_t now = A0 ? rd64(A0) : ((uint64_t)time(NULL) + SECONDS_FROM_1601_TO_1970) * FILETIME_TICKS_PER_SECOND;
    uint64_t not_before = rd64(A1 + CERT_INFO_NotBefore);
    uint64_t not_after = rd64(A1 + CERT_INFO_NotAfter);
    RET(now < not_before ? (uint64_t)(int64_t)-1 : now > not_after ? 1 : 0);
}

// CryptHashCertificate2(CNG algorithm name, flags, reserved, encoded, cbEncoded, hash, *cbHash)
void I_crypt32_dll_CryptHashCertificate2(CPU *c) {
    char *algorithm = A0 ? w16_to_utf8(PTR(A0)) : strdup("SHA1");
    uint64_t encoded = A3;
    uint32_t encoded_size = (uint32_t)AN(4);
    uint64_t out = AN(5);
    uint64_t size_inout = AN(6);
    uint8_t hash[MAX_HASH_BYTES];
    unsigned hash_size = 0;
    int hashed = hash_der(algorithm, PTR(encoded), encoded_size, hash, &hash_size);
    if (!hashed) {
        rt_log("[crypt32] CryptHashCertificate2(%s): unknown algorithm\n", algorithm);
        free(algorithm);
        set_last_error(NTE_BAD_ALGID);
        RET(0);
        return;
    }
    free(algorithm);
    if (!out) {
        wr32(size_inout, hash_size);
        RET(1);
        return;
    }
    if (rd32(size_inout) < hash_size) {
        wr32(size_inout, hash_size);
        set_last_error(ERROR_MORE_DATA_);
        RET(0);
        return;
    }
    memcpy(PTR(out), hash, hash_size);
    wr32(size_inout, hash_size);
    RET(1);
}

#else   // no OpenSSL: certificates are unavailable
int rt_cert_native(uint64_t context, void **x509, void **key) {
    return 0;
}

uint64_t rt_cert_from_x509(void *x509) {
    return 0;
}

static void not_supported(CPU *c, const char *function) {
    static int logged;
    if (!logged++)
        rt_log("[crypt32] %s: built without OpenSSL\n", function);
    set_last_error(NTE_NOT_SUPPORTED);
    RET(0);
}

void I_crypt32_dll_CryptEncodeObjectEx(CPU *c) {
    not_supported(c, "CryptEncodeObjectEx");
}

void I_crypt32_dll_CertCreateSelfSignCertificate(CPU *c) {
    not_supported(c, "CertCreateSelfSignCertificate");
}

void I_crypt32_dll_CertFreeCertificateContext(CPU *c) {
    RET(1);
}

void I_crypt32_dll_CertDuplicateCertificateContext(CPU *c) {
    RET(A0);
}

void I_crypt32_dll_CertOpenStore(CPU *c) {
    not_supported(c, "CertOpenStore");
}

void I_crypt32_dll_CertAddStoreToCollection(CPU *c) {
    not_supported(c, "CertAddStoreToCollection");
}

void I_crypt32_dll_CertCloseStore(CPU *c) {
    RET(1);
}

void I_crypt32_dll_CertAddCertificateContextToStore(CPU *c) {
    not_supported(c, "CertAddCertificateContextToStore");
}

void I_crypt32_dll_CertFindCertificateInStore(CPU *c) {
    set_last_error(CRYPT_E_NOT_FOUND);
    RET(0);
}

void I_crypt32_dll_CertVerifyTimeValidity(CPU *c) {
    RET(0);
}

void I_crypt32_dll_CryptHashCertificate2(CPU *c) {
    not_supported(c, "CryptHashCertificate2");
}
#endif
