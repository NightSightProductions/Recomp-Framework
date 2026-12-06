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

#define CRYPT_E_NOT_FOUND   0x80092004u
#define CRYPT_E_BAD_ENCODE  0x80092002u
#define NTE_NOT_SUPPORTED   0x80090029u
#define NTE_BAD_ALGID       0x80090008u
#define ERROR_MORE_DATA_    234u

static int ctrace = -1;   // RT_NET_TRACE=1: log each call
#define CT(...) do { if (ctrace < 0) ctrace = getenv("RT_NET_TRACE") != NULL; if (ctrace) rt_log(__VA_ARGS__); } while (0)

#ifdef RT_OPENSSL
#include <openssl/evp.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <openssl/rand.h>
#include <openssl/ec.h>

// ---------------- certificates ----------------
typedef struct Cert { uint64_t ctx; X509 *x; EVP_PKEY *key; struct Cert *next; } Cert;
typedef struct Store { int kind; Cert **certs; int n, cap; struct Store **sib; int nsib; } Store;   // kind 0 memory, 1 collection
static Cert *certs; static pthread_mutex_t cmu = PTHREAD_MUTEX_INITIALIZER;
static Cert *cert_of(uint64_t ctx) {
    pthread_mutex_lock(&cmu);
    Cert *c = certs; while (c && c->ctx != ctx) c = c->next;
    pthread_mutex_unlock(&cmu);
    return c;
}
// the native certificate and key behind a CERT_CONTEXT (NULL if it isn't one of ours)
int rt_cert_native(uint64_t ctx, void **x509, void **pkey) {
    Cert *c = cert_of(ctx); if (!c) return 0;
    if (x509) *x509 = c->x;
    if (pkey) *pkey = c->key;
    return 1;
}
static uint64_t make_context(X509 *x, EVP_PKEY *key, uint64_t store);
// a guest CERT_CONTEXT for a native certificate (a TLS peer's): takes its own reference
uint64_t rt_cert_from_x509(void *x509) {
    if (!x509) return 0;
    X509_up_ref((X509 *)x509);
    return make_context((X509 *)x509, NULL, 0);
}
static uint64_t dup_bytes(const void *p, size_t n) { uint8_t *d = malloc(n ? n : 1); if (n) memcpy(d, p, n); return G(d); }
static uint64_t dup_str(const char *s) { return dup_bytes(s, strlen(s) + 1); }
static uint64_t filetime_of(const ASN1_TIME *t) {
    struct tm tm; memset(&tm, 0, sizeof tm);
    if (!ASN1_TIME_to_tm(t, &tm)) return 0;
    return ((uint64_t)timegm(&tm) + 11644473600ull) * 10000000ull;
}
static void blob(uint64_t at, const void *p, size_t n) { wr32(at, (uint32_t)n); wr64(at + 8, dup_bytes(p, n)); }
static void oid_str(const ASN1_OBJECT *o, char *out, int n) { OBJ_obj2txt(out, n, o, 1); }
// CERT_CONTEXT { encoding +0, pbCertEncoded +8, cbCertEncoded +16, pCertInfo +24, hCertStore +32 } and CERT_INFO
// { version +0, serial +8, signature algorithm +24, issuer +48, NotBefore +64, NotAfter +72, subject +80, public key
// info +96 (algorithm +96, key bits +120), issuer/subject unique ids +144/+168, cExtension +192, rgExtension +200 }
static uint64_t make_context(X509 *x, EVP_PKEY *key, uint64_t store) {
    uint8_t *der = NULL; int n = i2d_X509(x, &der);
    if (n <= 0) return 0;
    uint64_t ci = G(calloc(1, 208)), ctx = G(calloc(1, 40));
    wr32(ctx, 0x10001); wr64(ctx + 8, dup_bytes(der, (size_t)n)); wr32(ctx + 16, (uint32_t)n); wr64(ctx + 24, ci); wr64(ctx + 32, store);
    OPENSSL_free(der);
    wr32(ci, (uint32_t)X509_get_version(x));
    const ASN1_INTEGER *sn = X509_get0_serialNumber(x);
    uint8_t le[64]; int sl = sn->length < 64 ? sn->length : 64;
    for (int i = 0; i < sl; i++) le[i] = sn->data[sl - 1 - i];   // CRYPT_INTEGER_BLOB is little-endian
    blob(ci + 8, le, (size_t)sl);
    char oid[128];
    const X509_ALGOR *sig = NULL; X509_get0_signature(NULL, &sig, x);
    const ASN1_OBJECT *so = NULL; X509_ALGOR_get0(&so, NULL, NULL, sig); oid_str(so, oid, sizeof oid); wr64(ci + 24, dup_str(oid));
    uint8_t *nd = NULL; int nl = i2d_X509_NAME(X509_get_issuer_name(x), &nd); blob(ci + 48, nd, (size_t)nl); OPENSSL_free(nd);
    wr64(ci + 64, filetime_of(X509_get0_notBefore(x))); wr64(ci + 72, filetime_of(X509_get0_notAfter(x)));
    nd = NULL; nl = i2d_X509_NAME(X509_get_subject_name(x), &nd); blob(ci + 80, nd, (size_t)nl); OPENSSL_free(nd);
    X509_PUBKEY *pk = X509_get_X509_PUBKEY(x);
    ASN1_OBJECT *ko = NULL; const unsigned char *kb = NULL; int kl = 0; X509_ALGOR *ka = NULL;
    if (X509_PUBKEY_get0_param(&ko, &kb, &kl, &ka, pk)) {
        oid_str(ko, oid, sizeof oid); wr64(ci + 96, dup_str(oid));
        int pt; const void *pv; X509_ALGOR_get0(NULL, &pt, &pv, ka);
        if (pt == V_ASN1_OBJECT) { uint8_t *pd = NULL; int pl = i2d_ASN1_OBJECT((ASN1_OBJECT *)pv, &pd); blob(ci + 104, pd, (size_t)pl); OPENSSL_free(pd); }
        blob(ci + 120, kb, (size_t)kl);
    }
    int ne = X509_get_ext_count(x);
    if (ne) {
        uint64_t ex = G(calloc((size_t)ne, 32));
        for (int i = 0; i < ne; i++) {
            X509_EXTENSION *e = X509_get_ext(x, i);
            oid_str(X509_EXTENSION_get_object(e), oid, sizeof oid);
            wr64(ex + 32ull * i, dup_str(oid)); wr32(ex + 32ull * i + 8, (uint32_t)X509_EXTENSION_get_critical(e));
            const ASN1_OCTET_STRING *v = X509_EXTENSION_get_data(e);
            blob(ex + 32ull * i + 16, ASN1_STRING_get0_data(v), (size_t)ASN1_STRING_length(v));
        }
        wr32(ci + 192, (uint32_t)ne); wr64(ci + 200, ex);
    }
    Cert *c = calloc(1, sizeof *c); c->ctx = ctx; c->x = x; c->key = key;
    pthread_mutex_lock(&cmu); c->next = certs; certs = c; pthread_mutex_unlock(&cmu);
    return ctx;
}

// ---------------- CryptEncodeObjectEx ----------------
// CERT_NAME_INFO { cRDN +0, rgRDN +8 } -> CERT_RDN { cRDNAttr +0, rgRDNAttr +8 } -> CERT_RDN_ATTR { pszObjId +0,
// dwValueType +8, Value { cbData +16, pbData +24 } }. For the string types Windows treats as Unicode (UTF8 13,
// BMP 12, UNIVERSAL 11, and every type under X509_UNICODE_NAME) the value is UTF-16.
static X509_NAME *name_from(uint64_t info, int unicode) {
    X509_NAME *nm = X509_NAME_new();
    uint32_t nr = rd32(info); uint64_t rdn = rd64(info + 8);
    for (uint32_t i = 0; i < nr; i++) {
        uint32_t na = rd32(rdn + 16ull * i); uint64_t at = rd64(rdn + 16ull * i + 8);
        for (uint32_t k = 0; k < na; k++) {
            uint64_t a = at + 32ull * k;
            const char *oid = PTR(rd64(a)); uint32_t type = rd32(a + 8), cb = rd32(a + 16); uint64_t pb = rd64(a + 24);
            ASN1_OBJECT *o = OBJ_txt2obj(oid, 1);
            if (!o) { X509_NAME_free(nm); return NULL; }
            int ok;
            if (unicode || type == 13 || type == 12 || type == 11 || type == 0) {
                uint32_t nch = cb / 2; uint16_t *w = calloc(nch + 1, 2); memcpy(w, PTR(pb), 2ull * nch);
                char *u = w16_to_utf8(w); free(w);
                ok = X509_NAME_add_entry_by_OBJ(nm, o, MBSTRING_UTF8, (const unsigned char *)u, -1, -1, k ? 1 : 0);
                free(u);
            } else {
                int t = type == 4 ? V_ASN1_PRINTABLESTRING : type == 7 ? V_ASN1_IA5STRING : type == 3 ? V_ASN1_NUMERICSTRING : MBSTRING_ASC;
                ok = X509_NAME_add_entry_by_OBJ(nm, o, t, PTR(pb), (int)cb, -1, k ? 1 : 0);
            }
            ASN1_OBJECT_free(o);
            if (!ok) { X509_NAME_free(nm); return NULL; }
        }
    }
    return nm;
}
// the encoded result: CRYPT_ENCODE_ALLOC_FLAG (0x8000) allocates it (LocalFree releases it); otherwise the usual
// size query / copy with ERROR_MORE_DATA
static int encode_out(CPU *c, const uint8_t *d, int n, uint32_t flags, uint64_t out, uint64_t pcb) {
    if (flags & 0x8000) { if (out) wr64(out, dup_bytes(d, (size_t)n)); if (pcb) wr32(pcb, (uint32_t)n); return 1; }
    if (!out) { wr32(pcb, (uint32_t)n); return 1; }
    if (rd32(pcb) < (uint32_t)n) { wr32(pcb, (uint32_t)n); set_last_error(ERROR_MORE_DATA_); return 0; }
    memcpy(PTR(out), d, (size_t)n); wr32(pcb, (uint32_t)n);
    return 1;
}
// CryptEncodeObjectEx(encoding, structType, info, flags, encodePara, *encoded, *cbEncoded)
void I_crypt32_dll_CryptEncodeObjectEx(CPU *c) {
    uint64_t type = A1, info = A2; uint32_t flags = (uint32_t)A3; uint64_t out = AN(5), pcb = AN(6);
    if (type == 7 || type == 20) {   // X509_NAME, X509_UNICODE_NAME
        X509_NAME *nm = name_from(info, type == 20);
        if (!nm) { set_last_error(CRYPT_E_BAD_ENCODE); RET(0); return; }
        uint8_t *d = NULL; int n = i2d_X509_NAME(nm, &d); X509_NAME_free(nm);
        if (n <= 0) { set_last_error(CRYPT_E_BAD_ENCODE); RET(0); return; }
        CT("[crypt32] CryptEncodeObjectEx(X509_NAME) -> %d bytes\n", n);
        int r = encode_out(c, d, n, flags, out, pcb); OPENSSL_free(d);
        RET(r); return;
    }
    rt_log("[crypt32] CryptEncodeObjectEx: structure %s not supported\n", type >> 16 ? (const char *)PTR(type) : "(numbered)");
    if (!(type >> 16)) rt_log("[crypt32]   structure number %llu\n", (unsigned long long)type);
    set_last_error(CRYPT_E_BAD_ENCODE); RET(0);
}

// ---------------- CertCreateSelfSignCertificate ----------------
static int64_t systemtime_unix(uint64_t st) {   // SYSTEMTIME { year, month, weekday, day, hour, minute, second, ms }
    struct tm tm; memset(&tm, 0, sizeof tm);
    tm.tm_year = rd16(st) - 1900; tm.tm_mon = rd16(st + 2) - 1; tm.tm_mday = rd16(st + 6);
    tm.tm_hour = rd16(st + 8); tm.tm_min = rd16(st + 10); tm.tm_sec = rd16(st + 12);
    return (int64_t)timegm(&tm);
}
static Store *new_store(int kind) { Store *s = calloc(1, sizeof *s); s->kind = kind; return s; }
static void store_add(Store *s, Cert *c) {
    if (s->n == s->cap) { s->cap = s->cap ? s->cap * 2 : 8; s->certs = realloc(s->certs, (size_t)s->cap * sizeof *s->certs); }
    s->certs[s->n++] = c;
}
// CertCreateSelfSignCertificate(key, CERT_NAME_BLOB *subject, flags, keyProvInfo, CRYPT_ALGORITHM_IDENTIFIER *sigAlg,
//                               SYSTEMTIME *start, SYSTEMTIME *end, CERT_EXTENSIONS *)
void I_crypt32_dll_CertCreateSelfSignCertificate(CPU *c) {
    uint64_t hkey = A0, subj = A1, alg = AN(4), start = AN(5), end = AN(6), exts = AN(7);
    if (hkey) rt_log("[crypt32] CertCreateSelfSignCertificate: an existing key isn't supported; making a new one\n");
    const char *sig_oid = alg && rd64(alg) ? (const char *)PTR(rd64(alg)) : "1.2.840.113549.1.1.11";
    int ec = !strncmp(sig_oid, "1.2.840.10045.4.3", 17);
    int ec384 = !strcmp(sig_oid, "1.2.840.10045.4.3.3");
    const EVP_MD *md = !strcmp(sig_oid, "1.2.840.10045.4.3.3") || !strcmp(sig_oid, "1.2.840.113549.1.1.12") ? EVP_sha384()
                     : !strcmp(sig_oid, "1.2.840.10045.4.3.4") || !strcmp(sig_oid, "1.2.840.113549.1.1.13") ? EVP_sha512()
                     : !strcmp(sig_oid, "1.2.840.113549.1.1.5") ? EVP_sha1() : EVP_sha256();
    EVP_PKEY *key = ec ? EVP_EC_gen(ec384 ? "P-384" : "P-256") : EVP_RSA_gen(2048);
    if (!key) { rt_log("[crypt32] key generation failed\n"); set_last_error(NTE_BAD_ALGID); RET(0); return; }
    X509 *x = X509_new();
    X509_set_version(x, 2);
    uint8_t sn[16]; RAND_bytes(sn, sizeof sn); sn[0] &= 0x7f;
    BIGNUM *bn = BN_bin2bn(sn, sizeof sn, NULL); BN_to_ASN1_INTEGER(bn, X509_get_serialNumber(x)); BN_free(bn);
    X509_NAME *nm = NULL;
    if (subj && rd32(subj)) { const unsigned char *p = PTR(rd64(subj + 8)); nm = d2i_X509_NAME(NULL, &p, rd32(subj)); }
    if (!nm) nm = X509_NAME_new();
    X509_set_subject_name(x, nm); X509_set_issuer_name(x, nm); X509_NAME_free(nm);
    int64_t t0 = start ? systemtime_unix(start) : (int64_t)time(NULL), t1 = end ? systemtime_unix(end) : t0 + 365 * 86400;
    ASN1_TIME_set(X509_getm_notBefore(x), (time_t)t0); ASN1_TIME_set(X509_getm_notAfter(x), (time_t)t1);
    X509_set_pubkey(x, key);
    if (exts) {   // CERT_EXTENSIONS { cExtension +0, rgExtension +8 } of CERT_EXTENSION { pszObjId, fCritical, Value }
        uint32_t ne = rd32(exts); uint64_t e = rd64(exts + 8);
        for (uint32_t i = 0; i < ne; i++) {
            uint64_t x0 = e + 32ull * i;
            ASN1_OBJECT *o = OBJ_txt2obj(PTR(rd64(x0)), 1);
            ASN1_OCTET_STRING *v = ASN1_OCTET_STRING_new(); ASN1_OCTET_STRING_set(v, PTR(rd64(x0 + 24)), (int)rd32(x0 + 16));
            X509_EXTENSION *xe = o ? X509_EXTENSION_create_by_OBJ(NULL, o, (int)rd32(x0 + 8), v) : NULL;
            if (xe) { X509_add_ext(x, xe, -1); X509_EXTENSION_free(xe); }
            ASN1_OBJECT_free(o); ASN1_OCTET_STRING_free(v);
        }
    }
    if (!X509_sign(x, key, md)) { rt_log("[crypt32] signing failed\n"); X509_free(x); EVP_PKEY_free(key); set_last_error(NTE_BAD_ALGID); RET(0); return; }
    Store *s = new_store(0);
    uint64_t ctx = make_context(x, key, G(s));
    store_add(s, cert_of(ctx));
    char name[256]; X509_NAME_oneline(X509_get_subject_name(x), name, sizeof name);
    CT("[crypt32] CertCreateSelfSignCertificate(%s, %s, %s) -> %llx\n", name, sig_oid, ec ? (ec384 ? "P-384" : "P-256") : "RSA 2048", (unsigned long long)ctx);
    RET(ctx);
}
void I_crypt32_dll_CertFreeCertificateContext(CPU *c) { RET(1); }   // kept: Schannel credentials may still use it
// CertDuplicateCertificateContext(ctx): the same context (never freed)
void I_crypt32_dll_CertDuplicateCertificateContext(CPU *c) { RET(A0); }

// ---------------- stores ----------------
// CertOpenStore(provider, encoding, prov, flags, para): MEMORY (2) and COLLECTION (11); system stores open empty
void I_crypt32_dll_CertOpenStore(CPU *c) {
    uint64_t prov = A0;
    int kind = prov == 11 ? 1 : 0;
    if (prov >> 16) CT("[crypt32] CertOpenStore(%s): an empty store\n", (const char *)PTR(prov));
    else if (prov != 2 && prov != 11) CT("[crypt32] CertOpenStore(provider %llu): an empty store\n", (unsigned long long)prov);
    RET(G(new_store(kind)));
}
void I_crypt32_dll_CertAddStoreToCollection(CPU *c) {
    Store *col = PTR(A0), *sib = PTR(A1);
    if (!col || !sib) { RET(0); return; }
    col->sib = realloc(col->sib, (size_t)(col->nsib + 1) * sizeof *col->sib); col->sib[col->nsib++] = sib;
    RET(1);
}
void I_crypt32_dll_CertCloseStore(CPU *c) { RET(1); }
// CertAddCertificateContextToStore(store, ctx, disposition, *added)
void I_crypt32_dll_CertAddCertificateContextToStore(CPU *c) {
    Store *s = PTR(A0); Cert *ce = cert_of(A1);
    if (!s || !ce) { set_last_error(CRYPT_E_NOT_FOUND); RET(0); return; }
    store_add(s, ce);
    if (A3) wr64(A3, A1);
    RET(1);
}
static void collect(Store *s, Cert **out, int *n, int cap) {
    for (int i = 0; i < s->n && *n < cap; i++) out[(*n)++] = s->certs[i];
    for (int i = 0; i < s->nsib; i++) collect(s->sib[i], out, n, cap);
}
static int hash_der(const char *alg, const uint8_t *d, size_t n, uint8_t *out, unsigned *ol) {
    const EVP_MD *md = !strcasecmp(alg, "SHA1") ? EVP_sha1() : !strcasecmp(alg, "SHA256") ? EVP_sha256() :
                       !strcasecmp(alg, "SHA384") ? EVP_sha384() : !strcasecmp(alg, "SHA512") ? EVP_sha512() :
                       !strcasecmp(alg, "MD5") ? EVP_md5() : NULL;
    return md && EVP_Digest(d, n, out, ol, md, NULL);
}
// CertFindCertificateInStore(store, encoding, findFlags, findType, para, prev): CERT_FIND_ANY (0) and
// CERT_FIND_SHA1_HASH (0x10000, a CRYPT_HASH_BLOB); the next match after prev
void I_crypt32_dll_CertFindCertificateInStore(CPU *c) {
    Store *s = PTR(A0); uint32_t type = (uint32_t)A3; uint64_t para = AN(4), prev = AN(5);
    Cert *all[256]; int n = 0;
    if (s) collect(s, all, &n, 256);
    int i = 0;
    if (prev) { while (i < n && all[i]->ctx != prev) i++; i++; }
    for (; i < n; i++) {
        Cert *ce = all[i];
        if (type == 0) { RET(ce->ctx); return; }
        if (type == 0x10000 && para) {
            uint8_t h[64]; unsigned hl = 0;
            if (hash_der("SHA1", PTR(rd64(ce->ctx + 8)), rd32(ce->ctx + 16), h, &hl) && rd32(para) == hl && !memcmp(PTR(rd64(para + 8)), h, hl)) { RET(ce->ctx); return; }
            continue;
        }
        static int said; if (said++ < 4) rt_log("[crypt32] CertFindCertificateInStore: find type 0x%x not supported\n", type);
        break;
    }
    set_last_error(CRYPT_E_NOT_FOUND); RET(0);
}
// CertVerifyTimeValidity(FILETIME *time or NULL (now), CERT_INFO *): -1 before NotBefore, 1 after NotAfter, 0 valid
void I_crypt32_dll_CertVerifyTimeValidity(CPU *c) {
    uint64_t now = A0 ? rd64(A0) : ((uint64_t)time(NULL) + 11644473600ull) * 10000000ull;
    uint64_t nb = rd64(A1 + 64), na = rd64(A1 + 72);
    RET(now < nb ? (uint64_t)(int64_t)-1 : now > na ? 1 : 0);
}
// CryptHashCertificate2(CNG algorithm name, flags, reserved, encoded, cbEncoded, hash, *cbHash)
void I_crypt32_dll_CryptHashCertificate2(CPU *c) {
    char *alg = A0 ? w16_to_utf8(PTR(A0)) : strdup("SHA1");
    uint64_t enc = A3; uint32_t n = (uint32_t)AN(4); uint64_t out = AN(5), pcb = AN(6);
    uint8_t h[64]; unsigned hl = 0;
    int ok = hash_der(alg, PTR(enc), n, h, &hl);
    if (!ok) { rt_log("[crypt32] CryptHashCertificate2(%s): unknown algorithm\n", alg); free(alg); set_last_error(NTE_BAD_ALGID); RET(0); return; }
    free(alg);
    if (!out) { wr32(pcb, hl); RET(1); return; }
    if (rd32(pcb) < hl) { wr32(pcb, hl); set_last_error(ERROR_MORE_DATA_); RET(0); return; }
    memcpy(PTR(out), h, hl); wr32(pcb, hl);
    RET(1);
}

#else   // no OpenSSL: certificates are unavailable
int rt_cert_native(uint64_t ctx, void **x509, void **pkey) { return 0; }
uint64_t rt_cert_from_x509(void *x509) { return 0; }
static void nosup(CPU *c, const char *fn) { static int said; if (!said++) rt_log("[crypt32] %s: built without OpenSSL\n", fn); set_last_error(NTE_NOT_SUPPORTED); RET(0); }
void I_crypt32_dll_CryptEncodeObjectEx(CPU *c) { nosup(c, "CryptEncodeObjectEx"); }
void I_crypt32_dll_CertCreateSelfSignCertificate(CPU *c) { nosup(c, "CertCreateSelfSignCertificate"); }
void I_crypt32_dll_CertFreeCertificateContext(CPU *c) { RET(1); }
void I_crypt32_dll_CertDuplicateCertificateContext(CPU *c) { RET(A0); }
void I_crypt32_dll_CertOpenStore(CPU *c) { nosup(c, "CertOpenStore"); }
void I_crypt32_dll_CertAddStoreToCollection(CPU *c) { nosup(c, "CertAddStoreToCollection"); }
void I_crypt32_dll_CertCloseStore(CPU *c) { RET(1); }
void I_crypt32_dll_CertAddCertificateContextToStore(CPU *c) { nosup(c, "CertAddCertificateContextToStore"); }
void I_crypt32_dll_CertFindCertificateInStore(CPU *c) { set_last_error(CRYPT_E_NOT_FOUND); RET(0); }
void I_crypt32_dll_CertVerifyTimeValidity(CPU *c) { RET(0); }
void I_crypt32_dll_CryptHashCertificate2(CPU *c) { nosup(c, "CryptHashCertificate2"); }
#endif
