#include "ecdsa_p256.h"
#include "sigv4.h"

#include <fcntl.h>
#include <string.h>
#include <unistd.h>

/* 256-bit unsigned integer, little-endian limbs (w[0] = LSW, w[7] = MSW). */
typedef struct P256Int {
    uint32_t w[8];
} P256Int;

typedef struct P256Jac {
    P256Int x;
    P256Int y;
    P256Int z;
    bool inf;
} P256Jac;

/* NIST P-256 field prime p */
static const P256Int kP = {{
    0xFFFFFFFFU, 0xFFFFFFFFU, 0xFFFFFFFFU, 0x00000000U,
    0x00000000U, 0x00000000U, 0x00000001U, 0xFFFFFFFFU
}};

/* NIST P-256 curve order n */
static const P256Int kN = {{
    0xFC632551U, 0xF3B9CAC2U, 0xA7179E84U, 0xBCE6FAADU,
    0xFFFFFFFFU, 0xFFFFFFFFU, 0x00000000U, 0xFFFFFFFFU
}};

/* Base point G = (Gx, Gy) */
static const P256Int kGx = {{
    0xD898C296U, 0xF4A13945U, 0x2DEB33A0U, 0x77037D81U,
    0x63A440F2U, 0xF8BCE6E5U, 0xE12C4247U, 0x6B17D1F2U
}};

static const P256Int kGy = {{
    0x37BF51F5U, 0xCBB64068U, 0x6B315ECEU, 0x2BCE3357U,
    0x7C0F9E16U, 0x8EE7EB4AU, 0xFE1A7F9BU, 0x4FE342E2U
}};

static void int_from_be(P256Int *out, const uint8_t be[32]) {
    for (int i = 0; i < 8; i++) {
        int o = 28 - i * 4;
        out->w[i] = ((uint32_t)be[o] << 24) |
                    ((uint32_t)be[o + 1] << 16) |
                    ((uint32_t)be[o + 2] << 8) |
                    ((uint32_t)be[o + 3]);
    }
}

static void int_to_be(uint8_t be[32], const P256Int *a) {
    for (int i = 0; i < 8; i++) {
        int o = 28 - i * 4;
        be[o]     = (uint8_t)(a->w[i] >> 24);
        be[o + 1] = (uint8_t)(a->w[i] >> 16);
        be[o + 2] = (uint8_t)(a->w[i] >> 8);
        be[o + 3] = (uint8_t)(a->w[i]);
    }
}

static bool int_is_zero(const P256Int *a) {
    uint32_t x = 0;
    for (int i = 0; i < 8; i++) x |= a->w[i];
    return x == 0;
}

static int int_cmp(const P256Int *a, const P256Int *b) {
    for (int i = 7; i >= 0; i--) {
        if (a->w[i] > b->w[i]) return 1;
        if (a->w[i] < b->w[i]) return -1;
    }
    return 0;
}

static bool int_get_bit(const P256Int *a, int bit) {
    return ((a->w[bit >> 5] >> (bit & 31)) & 1U) != 0U;
}

static uint32_t int_add_raw(P256Int *out, const P256Int *a, const P256Int *b) {
    uint64_t carry = 0;
    for (int i = 0; i < 8; i++) {
        uint64_t s = (uint64_t)a->w[i] + (uint64_t)b->w[i] + carry;
        out->w[i] = (uint32_t)s;
        carry = s >> 32;
    }
    return (uint32_t)carry;
}

static uint32_t int_sub_raw(P256Int *out, const P256Int *a, const P256Int *b) {
    uint64_t borrow = 0;
    for (int i = 0; i < 8; i++) {
        uint64_t av = (uint64_t)a->w[i];
        uint64_t bv = (uint64_t)b->w[i] + borrow;
        if (av >= bv) {
            out->w[i] = (uint32_t)(av - bv);
            borrow = 0;
        } else {
            out->w[i] = (uint32_t)((1ULL << 32) + av - bv);
            borrow = 1;
        }
    }
    return (uint32_t)borrow;
}

static void fe_add_mod(P256Int *out, const P256Int *a, const P256Int *b, const P256Int *m) {
    P256Int t;
    uint32_t carry = int_add_raw(&t, a, b);
    if (carry || int_cmp(&t, m) >= 0) {
        int_sub_raw(&t, &t, m);
    }
    *out = t;
}

static void fe_sub_mod(P256Int *out, const P256Int *a, const P256Int *b, const P256Int *m) {
    P256Int t;
    uint32_t borrow = int_sub_raw(&t, a, b);
    if (borrow) {
        int_add_raw(&t, &t, m);
    }
    *out = t;
}

static void fe_reduce_mod(P256Int *out, const P256Int *a, const P256Int *m) {
    P256Int t = *a;
    while (int_cmp(&t, m) >= 0) {
        int_sub_raw(&t, &t, m);
    }
    *out = t;
}

/* Simple, rock-solid 256-bit modular multiplication: r = (a * b) mod m. */
static void fe_mul_mod(P256Int *out, const P256Int *a, const P256Int *b, const P256Int *m) {
    P256Int r;
    memset(&r, 0, sizeof(r));
    P256Int am;
    fe_reduce_mod(&am, a, m);
    for (int i = 255; i >= 0; i--) {
        fe_add_mod(&r, &r, &r, m);
        if (int_get_bit(b, i)) {
            fe_add_mod(&r, &r, &am, m);
        }
    }
    *out = r;
}

static void fe_sqr_mod(P256Int *out, const P256Int *a, const P256Int *m) {
    fe_mul_mod(out, a, a, m);
}

/* Modular inverse via Fermat's little theorem: a^(m - 2) mod m. */
static void fe_inv_mod(P256Int *out, const P256Int *a, const P256Int *m) {
    P256Int two = {{ 2U, 0, 0, 0, 0, 0, 0, 0 }};
    P256Int exp;
    int_sub_raw(&exp, m, &two);
    P256Int r = {{ 1U, 0, 0, 0, 0, 0, 0, 0 }};
    P256Int base;
    fe_reduce_mod(&base, a, m);
    for (int i = 255; i >= 0; i--) {
        fe_sqr_mod(&r, &r, m);
        if (int_get_bit(&exp, i)) {
            fe_mul_mod(&r, &r, &base, m);
        }
    }
    *out = r;
}

/* Jacobian point doubling for a = -3 mod p: R = 2*P */
static void pt_double(P256Jac *r, const P256Jac *p) {
    if (p->inf || int_is_zero(&p->y)) {
        memset(r, 0, sizeof(*r));
        r->inf = true;
        return;
    }
    P256Int delta, gamma, beta, alpha, t1, t2, t3;
    fe_sqr_mod(&delta, &p->z, &kP);           /* Z1^2 */
    fe_sqr_mod(&gamma, &p->y, &kP);           /* Y1^2 */
    fe_mul_mod(&beta, &p->x, &gamma, &kP);    /* X1 * Y1^2 */

    fe_sub_mod(&t1, &p->x, &delta, &kP);      /* X1 - Z1^2 */
    fe_add_mod(&t2, &p->x, &delta, &kP);      /* X1 + Z1^2 */
    fe_mul_mod(&t3, &t1, &t2, &kP);           /* (X1 - Z1^2)(X1 + Z1^2) */
    fe_add_mod(&alpha, &t3, &t3, &kP);
    fe_add_mod(&alpha, &alpha, &t3, &kP);     /* alpha = 3*(X1^2 - Z1^4) */

    /* X3 = alpha^2 - 8*beta */
    fe_sqr_mod(&t1, &alpha, &kP);
    fe_add_mod(&t2, &beta, &beta, &kP);       /* 2*beta */
    fe_add_mod(&t2, &t2, &t2, &kP);           /* 4*beta */
    fe_add_mod(&t3, &t2, &t2, &kP);           /* 8*beta */
    P256Int x3;
    fe_sub_mod(&x3, &t1, &t3, &kP);

    /* Z3 = (Y1 + Z1)^2 - gamma - delta */
    fe_add_mod(&t1, &p->y, &p->z, &kP);
    fe_sqr_mod(&t1, &t1, &kP);
    fe_sub_mod(&t1, &t1, &gamma, &kP);
    P256Int z3;
    fe_sub_mod(&z3, &t1, &delta, &kP);

    /* Y3 = alpha*(4*beta - X3) - 8*gamma^2 */
    fe_sub_mod(&t1, &t2, &x3, &kP);
    fe_mul_mod(&t1, &alpha, &t1, &kP);
    fe_sqr_mod(&t2, &gamma, &kP);             /* gamma^2 */
    fe_add_mod(&t2, &t2, &t2, &kP);           /* 2*gamma^2 */
    fe_add_mod(&t2, &t2, &t2, &kP);           /* 4*gamma^2 */
    fe_add_mod(&t2, &t2, &t2, &kP);           /* 8*gamma^2 */
    P256Int y3;
    fe_sub_mod(&y3, &t1, &t2, &kP);

    r->x = x3;
    r->y = y3;
    r->z = z3;
    r->inf = false;
}

/* Jacobian point addition: R = P + Q */
static void pt_add(P256Jac *r, const P256Jac *p, const P256Jac *q) {
    if (p->inf) { *r = *q; return; }
    if (q->inf) { *r = *p; return; }

    P256Int z1z1, z2z2, u1, u2, s1, s2, h, rr, t1, t2;
    fe_sqr_mod(&z1z1, &p->z, &kP);
    fe_sqr_mod(&z2z2, &q->z, &kP);
    fe_mul_mod(&u1, &p->x, &z2z2, &kP);
    fe_mul_mod(&u2, &q->x, &z1z1, &kP);

    fe_mul_mod(&t1, &q->z, &z2z2, &kP);
    fe_mul_mod(&s1, &p->y, &t1, &kP);
    fe_mul_mod(&t2, &p->z, &z1z1, &kP);
    fe_mul_mod(&s2, &q->y, &t2, &kP);

    if (int_cmp(&u1, &u2) == 0) {
        if (int_cmp(&s1, &s2) == 0) {
            pt_double(r, p);
        } else {
            memset(r, 0, sizeof(*r));
            r->inf = true;
        }
        return;
    }

    fe_sub_mod(&h, &u2, &u1, &kP);
    fe_add_mod(&t1, &h, &h, &kP);             /* 2*h */
    P256Int i;
    fe_sqr_mod(&i, &t1, &kP);                 /* (2*h)^2 */
    P256Int j;
    fe_mul_mod(&j, &h, &i, &kP);              /* h * i */
    fe_sub_mod(&rr, &s2, &s1, &kP);
    fe_add_mod(&rr, &rr, &rr, &kP);           /* 2*(s2 - s1) */
    P256Int v;
    fe_mul_mod(&v, &u1, &i, &kP);             /* u1 * i */

    /* X3 = r^2 - j - 2*v */
    fe_sqr_mod(&t1, &rr, &kP);
    fe_sub_mod(&t1, &t1, &j, &kP);
    fe_add_mod(&t2, &v, &v, &kP);
    P256Int x3;
    fe_sub_mod(&x3, &t1, &t2, &kP);

    /* Y3 = r*(v - X3) - 2*s1*j */
    fe_sub_mod(&t1, &v, &x3, &kP);
    fe_mul_mod(&t1, &rr, &t1, &kP);
    fe_mul_mod(&t2, &s1, &j, &kP);
    fe_add_mod(&t2, &t2, &t2, &kP);
    P256Int y3;
    fe_sub_mod(&y3, &t1, &t2, &kP);

    /* Z3 = ((Z1 + Z2)^2 - Z1Z1 - Z2Z2) * h */
    fe_add_mod(&t1, &p->z, &q->z, &kP);
    fe_sqr_mod(&t1, &t1, &kP);
    fe_sub_mod(&t1, &t1, &z1z1, &kP);
    fe_sub_mod(&t1, &t1, &z2z2, &kP);
    P256Int z3;
    fe_mul_mod(&z3, &t1, &h, &kP);

    r->x = x3;
    r->y = y3;
    r->z = z3;
    r->inf = false;
}

static void pt_mul(P256Jac *r, const P256Int *k, const P256Jac *p) {
    P256Jac acc;
    memset(&acc, 0, sizeof(acc));
    acc.inf = true;
    for (int i = 255; i >= 0; i--) {
        pt_double(&acc, &acc);
        if (int_get_bit(k, i)) {
            pt_add(&acc, &acc, p);
        }
    }
    *r = acc;
}

static bool pt_to_affine(P256Int *x_out, P256Int *y_out, const P256Jac *p) {
    if (p->inf || int_is_zero(&p->z)) return false;
    P256Int zinv, zinv2, zinv3;
    fe_inv_mod(&zinv, &p->z, &kP);
    fe_sqr_mod(&zinv2, &zinv, &kP);
    fe_mul_mod(&zinv3, &zinv2, &zinv, &kP);
    fe_mul_mod(x_out, &p->x, &zinv2, &kP);
    fe_mul_mod(y_out, &p->y, &zinv3, &kP);
    return true;
}

static void base_point(P256Jac *g) {
    g->x = kGx;
    g->y = kGy;
    memset(&g->z, 0, sizeof(g->z));
    g->z.w[0] = 1U;
    g->inf = false;
}

bool pi_p256_pubkey(const uint8_t priv[32], uint8_t pub_x[32], uint8_t pub_y[32]) {
    if (!priv || !pub_x || !pub_y) return false;
    P256Int d;
    int_from_be(&d, priv);
    if (int_is_zero(&d) || int_cmp(&d, &kN) >= 0) return false;
    P256Jac g, q;
    base_point(&g);
    pt_mul(&q, &d, &g);
    P256Int ax, ay;
    if (!pt_to_affine(&ax, &ay, &q)) return false;
    int_to_be(pub_x, &ax);
    int_to_be(pub_y, &ay);
    return true;
}

bool pi_p256_keygen(uint8_t priv[32], uint8_t pub_x[32], uint8_t pub_y[32]) {
    if (!priv || !pub_x || !pub_y) return false;
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0) return false;
    for (int tries = 0; tries < 64; tries++) {
        size_t off = 0;
        while (off < 32) {
            ssize_t r = read(fd, priv + off, 32 - off);
            if (r <= 0) { close(fd); return false; }
            off += (size_t)r;
        }
        P256Int d;
        int_from_be(&d, priv);
        if (!int_is_zero(&d) && int_cmp(&d, &kN) < 0) {
            close(fd);
            return pi_p256_pubkey(priv, pub_x, pub_y);
        }
    }
    close(fd);
    return false;
}

/* RFC 6979 deterministic nonce generation (HMAC-SHA256, qlen = 256 bits) */
static bool rfc6979_generate_k(const uint8_t priv[32], const uint8_t h1[32], P256Int *k_out) {
    uint8_t v[32], k[32];
    memset(v, 0x01, 32);
    memset(k, 0x00, 32);

    P256Int z;
    int_from_be(&z, h1);
    fe_reduce_mod(&z, &z, &kN);
    uint8_t h_mod[32];
    int_to_be(h_mod, &z);

    uint8_t buf[32 + 1 + 32 + 32];
    memcpy(buf, v, 32);
    buf[32] = 0x00;
    memcpy(buf + 33, priv, 32);
    memcpy(buf + 65, h_mod, 32);
    pi_hmac_sha256(k, 32, buf, sizeof(buf), k);
    pi_hmac_sha256(k, 32, v, 32, v);

    memcpy(buf, v, 32);
    buf[32] = 0x01;
    memcpy(buf + 33, priv, 32);
    memcpy(buf + 65, h_mod, 32);
    pi_hmac_sha256(k, 32, buf, sizeof(buf), k);
    pi_hmac_sha256(k, 32, v, 32, v);

    for (int tries = 0; tries < 64; tries++) {
        pi_hmac_sha256(k, 32, v, 32, v);
        P256Int cand;
        int_from_be(&cand, v);
        if (!int_is_zero(&cand) && int_cmp(&cand, &kN) < 0) {
            *k_out = cand;
            return true;
        }
        uint8_t retry[33];
        memcpy(retry, v, 32);
        retry[32] = 0x00;
        pi_hmac_sha256(k, 32, retry, 33, k);
        pi_hmac_sha256(k, 32, v, 32, v);
    }
    return false;
}

bool pi_p256_sign_hash(const uint8_t priv[32], const uint8_t hash[32], uint8_t sig_rs[64]) {
    if (!priv || !hash || !sig_rs) return false;
    P256Int d, z;
    int_from_be(&d, priv);
    if (int_is_zero(&d) || int_cmp(&d, &kN) >= 0) return false;
    int_from_be(&z, hash);
    fe_reduce_mod(&z, &z, &kN);

    P256Int k;
    if (!rfc6979_generate_k(priv, hash, &k)) return false;

    P256Jac g, p;
    base_point(&g);
    pt_mul(&p, &k, &g);
    P256Int rx, ry;
    if (!pt_to_affine(&rx, &ry, &p)) return false;

    P256Int r;
    fe_reduce_mod(&r, &rx, &kN);
    if (int_is_zero(&r)) return false;

    P256Int kinv, rd, tmp, s;
    fe_inv_mod(&kinv, &k, &kN);
    fe_mul_mod(&rd, &r, &d, &kN);
    fe_add_mod(&tmp, &z, &rd, &kN);
    fe_mul_mod(&s, &kinv, &tmp, &kN);
    if (int_is_zero(&s)) return false;

    int_to_be(sig_rs, &r);
    int_to_be(sig_rs + 32, &s);
    return true;
}

bool pi_p256_verify_hash(const uint8_t pub_x[32], const uint8_t pub_y[32], const uint8_t hash[32], const uint8_t sig_rs[64]) {
    if (!pub_x || !pub_y || !hash || !sig_rs) return false;
    P256Int qx, qy, r, s, z;
    int_from_be(&qx, pub_x);
    int_from_be(&qy, pub_y);
    int_from_be(&r, sig_rs);
    int_from_be(&s, sig_rs + 32);
    int_from_be(&z, hash);
    fe_reduce_mod(&z, &z, &kN);

    if (int_cmp(&qx, &kP) >= 0 || int_cmp(&qy, &kP) >= 0) return false;
    if (int_is_zero(&r) || int_cmp(&r, &kN) >= 0) return false;
    if (int_is_zero(&s) || int_cmp(&s, &kN) >= 0) return false;

    P256Int w, u1, u2;
    fe_inv_mod(&w, &s, &kN);
    fe_mul_mod(&u1, &z, &w, &kN);
    fe_mul_mod(&u2, &r, &w, &kN);

    P256Jac g, q, p1, p2, sum;
    base_point(&g);
    q.x = qx;
    q.y = qy;
    memset(&q.z, 0, sizeof(q.z));
    q.z.w[0] = 1U;
    q.inf = false;

    pt_mul(&p1, &u1, &g);
    pt_mul(&p2, &u2, &q);
    pt_add(&sum, &p1, &p2);

    P256Int sx, sy;
    if (!pt_to_affine(&sx, &sy, &sum)) return false;
    P256Int v;
    fe_reduce_mod(&v, &sx, &kN);
    return int_cmp(&v, &r) == 0;
}
