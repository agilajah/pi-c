#include "sigv4.h"
#include "oauth.h"
#include "str.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

void pi_hex_lower(const uint8_t *in, size_t len, char *out) {
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        out[i * 2]     = hex[(in[i] >> 4) & 0x0f];
        out[i * 2 + 1] = hex[in[i] & 0x0f];
    }
    out[len * 2] = '\0';
}

void pi_hmac_sha256(const uint8_t *key, size_t key_len, const uint8_t *data, size_t data_len, uint8_t out[32]) {
    uint8_t k_block[64];
    memset(k_block, 0, sizeof(k_block));
    if (key_len > 64) {
        pi_sha256(key, key_len, k_block);
    } else if (key && key_len > 0) {
        memcpy(k_block, key, key_len);
    }

    uint8_t ipad[64], opad[64];
    for (size_t i = 0; i < 64; i++) {
        ipad[i] = (uint8_t)(k_block[i] ^ 0x36);
        opad[i] = (uint8_t)(k_block[i] ^ 0x5c);
    }

    size_t inner_len = 64 + data_len;
    uint8_t *inner = (uint8_t *)malloc(inner_len);
    if (!inner) { memset(out, 0, 32); return; }
    memcpy(inner, ipad, 64);
    if (data && data_len > 0) memcpy(inner + 64, data, data_len);
    uint8_t inner_hash[32];
    pi_sha256(inner, inner_len, inner_hash);
    free(inner);

    uint8_t outer[64 + 32];
    memcpy(outer, opad, 64);
    memcpy(outer + 64, inner_hash, 32);
    pi_sha256(outer, sizeof(outer), out);
}

static void derive_signing_key(const char *secret, const char *date_stamp, const char *region, const char *service, uint8_t out[32]) {
    StrBuf ksecret;
    sb_init(&ksecret);
    sb_printf(&ksecret, "AWS4%s", secret ? secret : "");
    uint8_t k_date[32], k_region[32], k_service[32];
    pi_hmac_sha256((const uint8_t *)ksecret.data, ksecret.len,
                   (const uint8_t *)date_stamp, strlen(date_stamp), k_date);
    sb_free(&ksecret);
    pi_hmac_sha256(k_date, 32, (const uint8_t *)region, strlen(region), k_region);
    pi_hmac_sha256(k_region, 32, (const uint8_t *)service, strlen(service), k_service);
    pi_hmac_sha256(k_service, 32, (const uint8_t *)"aws4_request", 12, out);
}

bool pi_sigv4_sign(const PiSigV4Input *in, PiSigV4Output *out) {
    if (!in || !out || !in->method || !in->host || !in->service || !in->region ||
        !in->access_key || !in->access_key[0] || !in->secret_key || !in->secret_key[0]) {
        return false;
    }
    memset(out, 0, sizeof(*out));

    if (in->amz_date && strlen(in->amz_date) >= 16) {
        snprintf(out->amz_date, sizeof(out->amz_date), "%s", in->amz_date);
    } else {
        time_t now = time(NULL);
        struct tm g;
        gmtime_r(&now, &g);
        strftime(out->amz_date, sizeof(out->amz_date), "%Y%m%dT%H%M%SZ", &g);
    }

    char date_stamp[16];
    memcpy(date_stamp, out->amz_date, 8);
    date_stamp[8] = '\0';

    uint8_t phash[32];
    pi_sha256((const uint8_t *)(in->payload ? in->payload : ""), in->payload_len, phash);
    pi_hex_lower(phash, 32, out->payload_sha256);

    bool has_ct = (in->content_type && in->content_type[0]);
    bool has_tok = (in->session_token && in->session_token[0]);

    /* Canonical headers must be lowercase and sorted alphabetically */
    StrBuf chdrs;
    sb_init(&chdrs);
    StrBuf shdrs;
    sb_init(&shdrs);
    if (has_ct) {
        sb_printf(&chdrs, "content-type:%s\n", in->content_type);
        sb_puts(&shdrs, "content-type;");
    }
    sb_printf(&chdrs, "host:%s\n", in->host);
    sb_puts(&shdrs, "host;x-amz-content-sha256;x-amz-date");
    sb_printf(&chdrs, "x-amz-content-sha256:%s\n", out->payload_sha256);
    sb_printf(&chdrs, "x-amz-date:%s\n", out->amz_date);
    if (has_tok) {
        sb_printf(&chdrs, "x-amz-security-token:%s\n", in->session_token);
        sb_puts(&shdrs, ";x-amz-security-token");
    }

    StrBuf creq;
    sb_init(&creq);
    sb_printf(&creq, "%s\n%s\n%s\n%s\n%s\n%s",
        in->method,
        (in->canonical_uri && in->canonical_uri[0]) ? in->canonical_uri : "/",
        in->canonical_query ? in->canonical_query : "",
        chdrs.data,
        shdrs.data,
        out->payload_sha256);
    sb_free(&chdrs);

    uint8_t creq_hash[32];
    char creq_hex[65];
    pi_sha256((const uint8_t *)creq.data, creq.len, creq_hash);
    pi_hex_lower(creq_hash, 32, creq_hex);
    sb_free(&creq);

    StrBuf scope;
    sb_init(&scope);
    sb_printf(&scope, "%s/%s/%s/aws4_request", date_stamp, in->region, in->service);

    StrBuf sts;
    sb_init(&sts);
    sb_printf(&sts, "AWS4-HMAC-SHA256\n%s\n%s\n%s", out->amz_date, scope.data, creq_hex);

    uint8_t k_sign[32];
    derive_signing_key(in->secret_key, date_stamp, in->region, in->service, k_sign);
    uint8_t sig_raw[32];
    char sig_hex[65];
    pi_hmac_sha256(k_sign, 32, (const uint8_t *)sts.data, sts.len, sig_raw);
    pi_hex_lower(sig_raw, 32, sig_hex);
    sb_free(&sts);

    snprintf(out->authorization, sizeof(out->authorization),
        "AWS4-HMAC-SHA256 Credential=%s/%s, SignedHeaders=%s, Signature=%s",
        in->access_key, scope.data, shdrs.data, sig_hex);

    sb_free(&scope);
    sb_free(&shdrs);
    return true;
}
