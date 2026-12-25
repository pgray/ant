#include <compat.h> // IWYU pragma: keep

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <winsock2.h>
#include <wincrypt.h>
#undef X509_NAME
#undef X509_EXTENSIONS
#undef X509_CERT_PAIR
#undef PKCS7_ISSUER_AND_SERIAL
#undef PKCS7_SIGNER_INFO
#undef OCSP_REQUEST
#undef OCSP_RESPONSE
#endif

#include <openssl/bio.h>
#include <openssl/bn.h>
#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/objects.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include "ant.h"
#include "errors.h"
#include "internal.h"
#include "gc/roots.h"
#include "silver/call.h"

#include "modules/buffer.h"
#include "modules/tls.h"
#include "modules/tls_peer.h"

static void peer_set_string(ant_t *js, ant_value_t obj, const char *key, const char *text) {
  js_set(js, obj, key, js_mkstr(js, text, strlen(text)));
}

static void peer_set_bio(ant_t *js, ant_value_t obj, const char *key, BIO *bio) {
  char *data = NULL;
  long len = BIO_get_mem_data(bio, &data);
  js_set(js, obj, key, js_mkstr(js, len > 0 ? data : "", len > 0 ? (size_t)len : 0));
}

static void peer_set_buffer(ant_t *js, ant_value_t obj, const char *key, const uint8_t *data, int len) {
  ArrayBufferData *ab = len > 0 ? create_array_buffer_data(js, (size_t)len) : NULL;
  if (!ab) return;
  memcpy(ab->data, data, (size_t)len);
  js_set(js, obj, key, create_typed_array(js, TYPED_ARRAY_UINT8, ab, 0, (size_t)len, js->builtins.buffer_proto));
}

static void peer_set_bignum(ant_t *js, ant_value_t obj, const char *key, const BIGNUM *number) {
  char *hex = number ? BN_bn2hex(number) : NULL;
  if (!hex) return;
  for (char *c = hex; *c; c++) if (*c >= 'a' && *c <= 'f') *c = (char)(*c - 'a' + 'A');
  peer_set_string(js, obj, key, hex);
  OPENSSL_free(hex);
}

static void peer_set_digest(ant_t *js, ant_value_t obj, const char *key, X509 *cert, const EVP_MD *md) {
  uint8_t digest[EVP_MAX_MD_SIZE];
  char text[EVP_MAX_MD_SIZE * 3 + 1] = {0};
  unsigned len = 0;

  if (!X509_digest(cert, md, digest, &len)) return;
  for (unsigned i = 0; i < len; i++) snprintf(text + i * 3, 4, i + 1 < len ? "%02X:" : "%02X", digest[i]);
  peer_set_string(js, obj, key, text);
}

static void peer_append(ant_t *js, ant_value_t obj, const char *key, ant_value_t value) {
  ant_value_t previous = js_get(js, obj, key);

  if (vtype(previous) == kTypeUndefined) js_set(js, obj, key, value);
  else if (vtype(previous) == kTypeArray) js_arr_push(js, previous, value);
  else {
    ant_value_t list = Ant_Array_Create(js);
    js_arr_push(js, list, previous);
    js_arr_push(js, list, value);
    js_set(js, obj, key, list);
  }
}

static ant_value_t peer_name(ant_t *js, const X509_NAME *name) {
  ant_value_t obj = Ant_Object_CreateBare(js);

  for (int i = 0; i < X509_NAME_entry_count(name); i++) {
    const X509_NAME_ENTRY *entry = X509_NAME_get_entry(name, i);
    const ASN1_OBJECT *type = X509_NAME_ENTRY_get_object(entry);
    int nid = OBJ_obj2nid(type);

    char oid[80];
    const char *key = nid == NID_undef ? NULL : OBJ_nid2sn(nid);
    if (!key && OBJ_obj2txt(oid, sizeof(oid), type, 1) > 0) key = oid;

    uint8_t *text = NULL;
    int len = ASN1_STRING_to_UTF8(&text, X509_NAME_ENTRY_get_data(entry));
    if (len < 0) continue;
    if (key) peer_append(js, obj, key, js_mkstr(js, (const char *)text, (size_t)len));
    OPENSSL_free(text);
  }

  return obj;
}

// A name that could be mistaken for more than one entry of the list is written as a quoted string (CVE-2021-44532).
static void peer_print_alt_name(BIO *out, const uint8_t *text, size_t len, bool utf8, const char *prefix) {
  bool safe = true;
  for (size_t i = 0; i < len && safe; i++) {
    uint8_t c = text[i];
    safe = c != '"' && c != '\\' && c != ',' && c != '\'' && c >= ' ' && (utf8 ? c != 0x7f : c <= '~');
  }

  if (!safe) BIO_write(out, "\"", 1);
  if (prefix) BIO_printf(out, "%s:", prefix);
  if (safe) {
    BIO_write(out, text, (int)len);
    return;
  }

  for (size_t i = 0; i < len; i++) {
    uint8_t c = text[i];
    if (c == '\\' || c == '"') BIO_printf(out, "\\%c", c);
    else if ((c >= ' ' && c != ',' && c <= '~') || (utf8 && (c & 0x80))) BIO_write(out, &text[i], 1);
    else BIO_printf(out, "\\u00%02x", c);
  }
  BIO_write(out, "\"", 1);
}

static void peer_print_ia5(BIO *out, const char *prefix, const ASN1_STRING *text) {
  BIO_printf(out, "%s:", prefix);
  peer_print_alt_name(out, ASN1_STRING_get0_data(text), (size_t)ASN1_STRING_length(text), false, NULL);
}

static void peer_print_ip(BIO *out, const ASN1_STRING *address) {
  const uint8_t *ip = ASN1_STRING_get0_data(address);
  int len = ASN1_STRING_length(address);

  BIO_printf(out, "IP Address:");
  if (len == 4) BIO_printf(out, "%d.%d.%d.%d", ip[0], ip[1], ip[2], ip[3]);
  else if (len == 16) for (int i = 0; i < 16; i += 2) BIO_printf(out, i ? ":%X" : "%X", ip[i] << 8 | ip[i + 1]);
  else BIO_printf(out, "<invalid>");
}

static void peer_print_general_name(BIO *out, const GENERAL_NAME *name) {
  switch (name->type) {
    case GEN_DNS: peer_print_ia5(out, "DNS", name->d.dNSName); break;
    case GEN_EMAIL: peer_print_ia5(out, "email", name->d.rfc822Name); break;
    case GEN_URI: peer_print_ia5(out, "URI", name->d.uniformResourceIdentifier); break;
    case GEN_IPADD: peer_print_ip(out, name->d.iPAddress); break;
    case GEN_DIRNAME: {
      char *text = X509_NAME_oneline(name->d.directoryName, NULL, 0);
      BIO_printf(out, "DirName:");
      if (text) peer_print_alt_name(out, (const uint8_t *)text, strlen(text), true, NULL);
      OPENSSL_free(text);
      break;
    }
    case GEN_RID: {
      char oid[80] = {0};
      OBJ_obj2txt(oid, sizeof(oid), name->d.registeredID, 1);
      BIO_printf(out, "Registered ID:%s", oid);
      break;
    }
    default: BIO_printf(out, "othername:<unsupported>"); break;
  }
}

static void peer_set_alt_names(ant_t *js, ant_value_t obj, X509 *cert) {
  GENERAL_NAMES *names = X509_get_ext_d2i(cert, NID_subject_alt_name, NULL, NULL);
  BIO *out = names ? BIO_new(BIO_s_mem()) : NULL;

  if (out) {
    int count = (int)sk_GENERAL_NAME_num(names);
    for (int i = 0; i < count; i++) {
      if (i) BIO_write(out, ", ", 2);
      peer_print_general_name(out, sk_GENERAL_NAME_value(names, i));
    }
    peer_set_bio(js, obj, "subjectaltname", out);
  }

  BIO_free(out);
  GENERAL_NAMES_free(names);
}

static void peer_set_info_access(ant_t *js, ant_value_t obj, X509 *cert) {
  AUTHORITY_INFO_ACCESS *access = X509_get_ext_d2i(cert, NID_info_access, NULL, NULL);
  if (!access) return;

  ant_value_t info = Ant_Object_CreateBare(js);
  int count = (int)sk_ACCESS_DESCRIPTION_num(access);

  for (int i = 0; i < count; i++) {
    const ACCESS_DESCRIPTION *item = sk_ACCESS_DESCRIPTION_value(access, i);
    const char *method = OBJ_nid2ln(OBJ_obj2nid(item->method));
    if (item->location->type != GEN_URI || !method) continue;

    char key[96];
    snprintf(key, sizeof(key), "%s - URI", method);
    ant_value_t list = js_get(js, info, key);
    if (vtype(list) != kTypeArray) js_set(js, info, key, list = Ant_Array_Create(js));

    const ASN1_STRING *uri = item->location->d.uniformResourceIdentifier;
    js_arr_push(js, list, js_mkstr(js, (const char *)ASN1_STRING_get0_data(uri), (size_t)ASN1_STRING_length(uri)));
  }

  js_set(js, obj, "infoAccess", info);
  AUTHORITY_INFO_ACCESS_free(access);
}

static void peer_set_rsa(ant_t *js, ant_value_t obj, const EVP_PKEY *key) {
  const RSA *rsa = EVP_PKEY_get0_RSA((EVP_PKEY *)key);
  const BIGNUM *n = NULL;
  const BIGNUM *e = NULL;
  uint8_t *der = NULL;
  if (!rsa) return;

  RSA_get0_key(rsa, &n, &e, NULL);
  peer_set_bignum(js, obj, "modulus", n);
  js_set(js, obj, "bits", Ant_Value_FromNumber(BN_num_bits(n)));

  char *exponent = BN_bn2hex(e);
  if (exponent) {
    char text[64];
    const char *digits = exponent;
    while (digits[0] == '0' && digits[1]) digits++;
    snprintf(text, sizeof(text), "0x%s", digits);
    peer_set_string(js, obj, "exponent", text);
    OPENSSL_free(exponent);
  }

  peer_set_buffer(js, obj, "pubkey", der, i2d_RSA_PUBKEY((RSA *)rsa, &der));
  OPENSSL_free(der);
}

static void peer_set_ec(ant_t *js, ant_value_t obj, const EVP_PKEY *key) {
  const EC_KEY *ec = EVP_PKEY_get0_EC_KEY((EVP_PKEY *)key);
  const EC_GROUP *group = ec ? EC_KEY_get0_group(ec) : NULL;
  if (!group) return;

  uint8_t *point = NULL;
  size_t len = EC_KEY_key2buf((EC_KEY *)ec, EC_KEY_get_conv_form(ec), &point, NULL);
  int nid = EC_GROUP_get_curve_name(group);
  const char *asn1 = nid ? OBJ_nid2sn(nid) : NULL;
  const char *nist = nid ? EC_curve_nid2nist(nid) : NULL;

  js_set(js, obj, "bits", Ant_Value_FromNumber(EC_GROUP_order_bits(group)));
  peer_set_buffer(js, obj, "pubkey", point, (int)len);
  if (asn1) peer_set_string(js, obj, "asn1Curve", asn1);
  if (nist) peer_set_string(js, obj, "nistCurve", nist);
  OPENSSL_free(point);
}

static void peer_set_time(ant_t *js, ant_value_t obj, const char *key, const ASN1_TIME *time) {
  BIO *out = BIO_new(BIO_s_mem());
  if (out && ASN1_TIME_print(out, time)) peer_set_bio(js, obj, key, out);
  BIO_free(out);
}

static void peer_set_key_usage(ant_t *js, ant_value_t obj, X509 *cert) {
  EXTENDED_KEY_USAGE *usage = X509_get_ext_d2i(cert, NID_ext_key_usage, NULL, NULL);
  if (!usage) return;

  ant_value_t list = Ant_Array_Create(js);
  int count = (int)sk_ASN1_OBJECT_num(usage);

  for (int i = 0; i < count; i++) {
    char oid[256];
    if (OBJ_obj2txt(oid, sizeof(oid), sk_ASN1_OBJECT_value(usage, i), 1) > 0)
      js_arr_push(js, list, js_mkstr(js, oid, strlen(oid)));
  }

  js_set(js, obj, "ext_key_usage", list);
  EXTENDED_KEY_USAGE_free(usage);
}

static ant_value_t peer_certificate_object(ant_t *js, X509 *cert) {
  ant_value_t obj = Ant_Object_CreateBare(js);

  js_set(js, obj, "subject", peer_name(js, X509_get_subject_name(cert)));
  js_set(js, obj, "issuer", peer_name(js, X509_get_issuer_name(cert)));
  peer_set_alt_names(js, obj, cert);
  peer_set_info_access(js, obj, cert);
  js_set(js, obj, "ca", Ant_Value_FromBool(X509_check_ca(cert) == 1));

  EVP_PKEY *key = X509_get_pubkey(cert);
  if (key && EVP_PKEY_id(key) == EVP_PKEY_RSA) peer_set_rsa(js, obj, key);
  else if (key && EVP_PKEY_id(key) == EVP_PKEY_EC) peer_set_ec(js, obj, key);
  EVP_PKEY_free(key);

  peer_set_time(js, obj, "valid_from", X509_get0_notBefore(cert));
  peer_set_time(js, obj, "valid_to", X509_get0_notAfter(cert));
  peer_set_digest(js, obj, "fingerprint", cert, EVP_sha1());
  peer_set_digest(js, obj, "fingerprint256", cert, EVP_sha256());
  peer_set_digest(js, obj, "fingerprint512", cert, EVP_sha512());
  peer_set_key_usage(js, obj, cert);

  BIGNUM *serial = ASN1_INTEGER_to_BN(X509_get0_serialNumber(cert), NULL);
  peer_set_bignum(js, obj, "serialNumber", serial);
  BN_free(serial);

  uint8_t *der = NULL;
  int len = i2d_X509(cert, &der);
  peer_set_buffer(js, obj, "raw", der, len);
  OPENSSL_free(der);

  return obj;
}

static STACK_OF(X509) *peer_chain(tlsuv_engine_t engine, long *result) {
  STACK_OF(X509) *chain = engine && engine->get_peer_chain ? engine->get_peer_chain(engine, result) : NULL;
  return chain && sk_X509_num(chain) > 0 ? chain : NULL;
}

ant_value_t Ant_TlsPeer_Certificate(ant_t *js, tlsuv_engine_t engine, bool detailed) {
  long result = 0;
  STACK_OF(X509) *chain = peer_chain(engine, &result);
  if (!chain) return Ant_Object_CreateBare(js);

  ant_value_t leaf = peer_certificate_object(js, sk_X509_value(chain, 0));
  ant_value_t last = leaf;
  int count = detailed ? (int)sk_X509_num(chain) : 0;

  for (int i = 1; i < count; i++) {
    ant_value_t issuer = peer_certificate_object(js, sk_X509_value(chain, i));
    js_set(js, last, "issuerCertificate", issuer);
    last = issuer;
  }

  X509 *root = count ? sk_X509_value(chain, count - 1) : NULL;
  if (root && X509_check_issued(root, root) == X509_V_OK) js_set(js, last, "issuerCertificate", last);
  return leaf;
}

static const char *peer_verify_code(long result) {
  switch (result) {
#define PEER_CODE(name) case X509_V_ERR_##name: return #name
    PEER_CODE(UNABLE_TO_GET_ISSUER_CERT);
    PEER_CODE(UNABLE_TO_GET_CRL);
    PEER_CODE(UNABLE_TO_DECRYPT_CERT_SIGNATURE);
    PEER_CODE(UNABLE_TO_DECRYPT_CRL_SIGNATURE);
    PEER_CODE(UNABLE_TO_DECODE_ISSUER_PUBLIC_KEY);
    PEER_CODE(CERT_SIGNATURE_FAILURE);
    PEER_CODE(CRL_SIGNATURE_FAILURE);
    PEER_CODE(CERT_NOT_YET_VALID);
    PEER_CODE(CERT_HAS_EXPIRED);
    PEER_CODE(CRL_NOT_YET_VALID);
    PEER_CODE(CRL_HAS_EXPIRED);
    PEER_CODE(ERROR_IN_CERT_NOT_BEFORE_FIELD);
    PEER_CODE(ERROR_IN_CERT_NOT_AFTER_FIELD);
    PEER_CODE(ERROR_IN_CRL_LAST_UPDATE_FIELD);
    PEER_CODE(ERROR_IN_CRL_NEXT_UPDATE_FIELD);
    PEER_CODE(OUT_OF_MEM);
    PEER_CODE(DEPTH_ZERO_SELF_SIGNED_CERT);
    PEER_CODE(SELF_SIGNED_CERT_IN_CHAIN);
    PEER_CODE(UNABLE_TO_GET_ISSUER_CERT_LOCALLY);
    PEER_CODE(UNABLE_TO_VERIFY_LEAF_SIGNATURE);
    PEER_CODE(CERT_CHAIN_TOO_LONG);
    PEER_CODE(CERT_REVOKED);
    PEER_CODE(INVALID_CA);
    PEER_CODE(PATH_LENGTH_EXCEEDED);
    PEER_CODE(INVALID_PURPOSE);
    PEER_CODE(CERT_UNTRUSTED);
    PEER_CODE(CERT_REJECTED);
    PEER_CODE(HOSTNAME_MISMATCH);
#undef PEER_CODE
    default: return "UNSPECIFIED";
  }
}

ant_value_t Ant_TlsPeer_Verify(ant_t *js, tlsuv_engine_t engine, const char *hostname, ant_value_t check_identity) {
  long result = X509_V_ERR_UNSPECIFIED;
  STACK_OF(X509) *chain = peer_chain(engine, &result);

  if (!chain || result != X509_V_OK) {
    const char *code = chain ? peer_verify_code(result) : "UNABLE_TO_GET_ISSUER_CERT";
    const char *reason = chain ? X509_verify_cert_error_string(result) : "the peer sent no certificate";
    ant_value_t error = Ant_Error_Create(js, JS_ERR_GENERIC, reason);
    peer_set_string(js, error, "code", code);
    return error;
  }

  GC_ROOT_SCOPE(root_mark, js);
  ant_value_t args[2] = { js_mkstr(js, hostname, strlen(hostname)), Ant_TlsPeer_Certificate(js, engine, true) };
  GC_ROOT_PIN(js, args[0]);
  GC_ROOT_PIN(js, args[1]);

  ant_value_t error = is_callable(check_identity)
    ? sv_call_value(js, check_identity, Ant_Value_Undefined, args, 2)
    : js_tls_check_server_identity(js, args, 2, Ant_Value_Undefined, Ant_Value_Undefined, Ant_Value_Undefined);

  if (is_err(error)) {
    error = js_take_thrown(js, error);
    return js_truthy(js, error) ? error : Ant_Error_Create(js, JS_ERR_GENERIC, "checkServerIdentity threw");
  }

  return js_truthy(js, error) ? error : Ant_Value_Undefined;
}
