/* p256.c - M52：NIST P-256（secp256r1）ECDHE。
 *
 * 8 个 32 位 limb，Montgomery 乘法（R = 2^256，p 的最低位为 0xFFFFFFFF，
 * 因此 n0 = 1），Jacobian 坐标做标量乘法。只实现 TLS 需要的
 * 「标量 * G」和「标量 * 对端点」，不做签名。
 */

#include "p256.h"

#include <stdint.h>

typedef struct { uint32_t v[8]; } fp;
typedef struct { fp X, Y, Z; } pt;

static const fp P = {{
    0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000001u, 0xFFFFFFFFu
}};

/* R^2 mod p */
static const fp R2 = {{
    0x00000003u, 0x00000000u, 0xFFFFFFFFu, 0xFFFFFFFBu,
    0xFFFFFFFEu, 0xFFFFFFFFu, 0xFFFFFFFDu, 0x00000004u
}};

/* 1 在 Montgomery 域 = R mod p */
static const fp ONE_M = {{
    0x00000001u, 0x00000000u, 0x00000000u, 0xFFFFFFFFu,
    0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFEu, 0x00000000u
}};

static const fp ONE = {{ 1u, 0u, 0u, 0u, 0u, 0u, 0u, 0u }};

/* a = p - 3 */
static const fp A = {{
    0xFFFFFFFCu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000001u, 0xFFFFFFFFu
}};

static const fp B = {{
    0x27D2604Bu, 0x3BCE3C3Eu, 0xCC53B0F6u, 0x651D06B0u,
    0x769886BCu, 0xB3EBBD55u, 0xAA3A93E7u, 0x5AC635D8u
}};

static const fp GX = {{
    0xD898C296u, 0xF4A13945u, 0x2DEB33A0u, 0x77037D81u,
    0x63A440F2u, 0xF8BCE6E5u, 0xE12C4247u, 0x6B17D1F2u
}};

static const fp GY = {{
    0x37BF51F5u, 0xCBB64068u, 0x6B315ECEu, 0x2BCE3357u,
    0x7C0F9E16u, 0x8EE7EB4Au, 0xFE1A7F9Bu, 0x4FE342E2u
}};

static void fp_copy(fp *r, const fp *a)
{
    int i;
    for (i = 0; i < 8; ++i) r->v[i] = a->v[i];
}

static int fp_is_zero(const fp *a)
{
    int i;
    uint32_t acc = 0u;
    for (i = 0; i < 8; ++i) acc |= a->v[i];
    return acc == 0u;
}

static int fp_cmp(const fp *a, const fp *b)
{
    int i;
    for (i = 7; i >= 0; --i) {
        if (a->v[i] > b->v[i]) return 1;
        if (a->v[i] < b->v[i]) return -1;
    }
    return 0;
}

static int fp_eq(const fp *a, const fp *b)
{
    int i;
    for (i = 0; i < 8; ++i) {
        if (a->v[i] != b->v[i]) return 0;
    }
    return 1;
}

static void fp_sub_raw(fp *r, const fp *a, const fp *b)
{
    int i;
    uint32_t borrow = 0u;
    for (i = 0; i < 8; ++i) {
        uint64_t sub = (uint64_t)a->v[i] - (uint64_t)b->v[i] - borrow;
        r->v[i] = (uint32_t)sub;
        borrow = (uint32_t)(sub >> 32) != 0u;
    }
}

static void fp_sub(fp *r, const fp *a, const fp *b)
{
    if (fp_cmp(a, b) >= 0) {
        fp_sub_raw(r, a, b);
    } else {
        fp t;
        fp_sub_raw(&t, b, a);
        fp_sub_raw(r, &P, &t);
    }
}

static void fp_add(fp *r, const fp *a, const fp *b)
{
    uint32_t t[9];
    uint64_t carry = 0u;
    int i;
    for (i = 0; i < 8; ++i) {
        uint64_t s = (uint64_t)a->v[i] + (uint64_t)b->v[i] + carry;
        t[i] = (uint32_t)s;
        carry = s >> 32;
    }
    t[8] = (uint32_t)carry;
    if (t[8] != 0u || fp_cmp((const fp *)t, &P) >= 0) {
        uint32_t borrow = 0u;
        for (i = 0; i < 8; ++i) {
            uint64_t sub = (uint64_t)t[i] - (uint64_t)P.v[i] - borrow;
            t[i] = (uint32_t)sub;
            borrow = (uint32_t)(sub >> 32) != 0u;
        }
        t[8] = 0u; /* 高 limb 被减掉 */
    }
    for (i = 0; i < 8; ++i) r->v[i] = t[i];
}

/* Montgomery 乘法：r = a * b / R mod p。 */
static void fp_mul(fp *r, const fp *a, const fp *b)
{
    uint32_t t[17];
    int i, j;

    for (i = 0; i < 17; ++i) t[i] = 0u;

    for (i = 0; i < 8; ++i) {
        uint64_t carry = 0u;
        for (j = 0; j < 8; ++j) {
            uint64_t uv = (uint64_t)t[i + j] +
                          (uint64_t)a->v[j] * (uint64_t)b->v[i] + carry;
            t[i + j] = (uint32_t)uv;
            carry = uv >> 32;
        }
        {
            int k = i + 8;
            uint64_t sum = (uint64_t)t[k] + carry;
            t[k] = (uint32_t)sum;
            carry = sum >> 32;
            while (carry != 0u && ++k < 17) {
                sum = (uint64_t)t[k] + carry;
                t[k] = (uint32_t)sum;
                carry = sum >> 32;
            }
        }
    }

    for (i = 0; i < 8; ++i) {
        uint32_t m = t[i]; /* n0 = 1 */
        uint64_t carry = 0u;
        for (j = 0; j < 8; ++j) {
            uint64_t uv = (uint64_t)t[i + j] +
                          (uint64_t)m * (uint64_t)P.v[j] + carry;
            t[i + j] = (uint32_t)uv;
            carry = uv >> 32;
        }
        {
            int k = i + 8;
            uint64_t sum = (uint64_t)t[k] + carry;
            t[k] = (uint32_t)sum;
            carry = sum >> 32;
            while (carry != 0u && ++k < 17) {
                sum = (uint64_t)t[k] + carry;
                t[k] = (uint32_t)sum;
                carry = sum >> 32;
            }
        }
    }

    /* 结果可能达到 2p（257 位），先保留第 9 个 limb，再减 p。 */
    {
        uint32_t res[9];
        for (i = 0; i < 9; ++i) res[i] = t[i + 8];
        if (res[8] != 0u || fp_cmp((const fp *)res, &P) >= 0) {
            uint32_t borrow = 0u;
            for (i = 0; i < 8; ++i) {
                uint64_t sub = (uint64_t)res[i] - (uint64_t)P.v[i] - borrow;
                res[i] = (uint32_t)sub;
                borrow = (uint32_t)(sub >> 32) != 0u;
            }
            res[8] = 0u;
        }
        for (i = 0; i < 8; ++i) r->v[i] = res[i];
    }
}

static void fp_sqr(fp *r, const fp *a)
{
    fp_mul(r, a, a);
}

static void fp_to_mont(fp *r, const fp *a)
{
    fp_mul(r, a, &R2);
}

static void fp_from_mont(fp *r, const fp *a)
{
    fp_mul(r, a, &ONE);
}

static void fp_pow(fp *r, const fp *a, const fp *e)
{
    fp res, base;
    int i;
    fp_copy(&res, &ONE_M);
    fp_copy(&base, a);
    for (i = 255; i >= 0; --i) {
        fp_sqr(&res, &res);
        if (((e->v[i >> 5] >> (i & 31)) & 1u) != 0u) {
            fp_mul(&res, &res, &base);
        }
    }
    fp_copy(r, &res);
}

static void fp_inv(fp *r, const fp *a)
{
    fp e;
    fp_copy(&e, &P);
    fp_sub_raw(&e, &e, &ONE); /* p - 1 */
    fp_sub_raw(&e, &e, &ONE); /* p - 2 */
    fp_pow(r, a, &e);
}

static void fp_from_bytes(fp *r, const uint8_t *b)
{
    int i, k;
    for (i = 0; i < 8; ++i) {
        uint32_t w = 0u;
        for (k = 0; k < 4; ++k) {
            w = (w << 8) | b[(7 - i) * 4 + k];
        }
        r->v[i] = w;
    }
}

static void fp_to_bytes(uint8_t *b, const fp *a)
{
    int i, k;
    for (i = 0; i < 8; ++i) {
        uint32_t w = a->v[i];
        for (k = 0; k < 4; ++k) {
            b[(7 - i) * 4 + k] = (uint8_t)(w >> (24 - 8 * k));
        }
    }
}

static void pt_inf(pt *r)
{
    fp_copy(&r->X, &ONE_M);
    fp_copy(&r->Y, &ONE_M);
    fp_copy(&r->Z, &ONE);
    r->Z.v[0] = 0u;
}

static int pt_is_inf(const pt *p)
{
    return fp_is_zero(&p->Z);
}

static void pt_double(pt *r, const pt *p)
{
    fp XX, YY, YYYY, ZZ, S, M, Z3;
    fp t1, t2;

    if (pt_is_inf(p) || fp_is_zero(&p->Y)) {
        pt_inf(r);
        return;
    }

    fp_sqr(&XX, &p->X);
    fp_sqr(&YY, &p->Y);
    fp_sqr(&YYYY, &YY);
    fp_sqr(&ZZ, &p->Z);

    /* S = 2 * ((X + YY)^2 - XX - YYYY) */
    fp_add(&t1, &p->X, &YY);
    fp_sqr(&t2, &t1);
    fp_sub(&t1, &t2, &XX);
    fp_sub(&t1, &t1, &YYYY);
    fp_add(&S, &t1, &t1);

    /* M = 3*XX + a*ZZ^2，a = -3 */
    fp_sqr(&t1, &ZZ);
    {
        fp am, zz2;
        fp_to_mont(&am, &A);
        fp_mul(&zz2, &t1, &am);
        fp_add(&t1, &XX, &XX);
        fp_add(&t1, &t1, &XX);
        fp_add(&M, &t1, &zz2);
    }

    /* X3 = M^2 - 2*S */
    fp_sqr(&t1, &M);
    fp_add(&t2, &S, &S);
    fp_sub(&t2, &t1, &t2);

    /* Y3 = M*(S - X3) - 8*YYYY */
    fp_sub(&t1, &S, &t2);
    fp_mul(&t1, &M, &t1);
    {
        fp eight;
        fp_copy(&eight, &YYYY);
        fp_add(&eight, &eight, &eight); /* 2 */
        fp_add(&eight, &eight, &eight); /* 4 */
        fp_add(&eight, &eight, &eight); /* 8 */
        fp_sub(&t1, &t1, &eight);
    }

    /* Z3 = (Y + Z)^2 - YY - ZZ = 2*Y*Z */
    fp_add(&Z3, &p->Y, &p->Z);
    fp_sqr(&Z3, &Z3);
    fp_sub(&Z3, &Z3, &YY);
    fp_sub(&Z3, &Z3, &ZZ);

    fp_copy(&r->X, &t2);
    fp_copy(&r->Y, &t1);
    fp_copy(&r->Z, &Z3);
}

static void pt_add(pt *r, const pt *p, const pt *q)
{
    fp Z1Z1, Z2Z2, U1, U2, S1, S2, H, R, HH, HHH, V;
    fp t1, t2, X3, Y3, Z3;

    if (pt_is_inf(p)) { fp_copy(&r->X, &q->X); fp_copy(&r->Y, &q->Y); fp_copy(&r->Z, &q->Z); return; }
    if (pt_is_inf(q)) { fp_copy(&r->X, &p->X); fp_copy(&r->Y, &p->Y); fp_copy(&r->Z, &p->Z); return; }

    fp_sqr(&Z1Z1, &p->Z);
    fp_sqr(&Z2Z2, &q->Z);
    fp_mul(&U1, &p->X, &Z2Z2);
    fp_mul(&U2, &q->X, &Z1Z1);
    fp_mul(&t1, &q->Z, &Z2Z2);
    fp_mul(&S1, &p->Y, &t1);
    fp_mul(&t1, &p->Z, &Z1Z1);
    fp_mul(&S2, &q->Y, &t1);

    if (fp_eq(&U1, &U2)) {
        if (fp_eq(&S1, &S2)) {
            pt_double(r, p);
        } else {
            pt_inf(r);
        }
        return;
    }

    fp_sub(&H, &U2, &U1);
    fp_sub(&R, &S2, &S1);
    fp_sqr(&HH, &H);
    fp_mul(&HHH, &HH, &H);
    fp_mul(&V, &U1, &HH);

    fp_sqr(&t1, &R);
    fp_sub(&t2, &t1, &HHH);
    fp_add(&t1, &V, &V);
    fp_sub(&X3, &t2, &t1);

    fp_sub(&t1, &V, &X3);
    fp_mul(&t2, &R, &t1);
    fp_mul(&t1, &S1, &HHH);
    fp_sub(&Y3, &t2, &t1);

    fp_mul(&Z3, &H, &p->Z);
    fp_mul(&Z3, &Z3, &q->Z);

    fp_copy(&r->X, &X3);
    fp_copy(&r->Y, &Y3);
    fp_copy(&r->Z, &Z3);
}

static void pt_mul(pt *r, const uint8_t scalar[32], const pt *base)
{
    int i;
    pt_inf(r);
    for (i = 0; i < 256; ++i) {
        uint8_t bit = (uint8_t)((scalar[i >> 3] >> (7 - (i & 7))) & 1u);
        pt_double(r, r);
        if (bit != 0u) pt_add(r, r, base);
    }
}

static void pt_base(pt *g)
{
    fp_to_mont(&g->X, &GX);
    fp_to_mont(&g->Y, &GY);
    fp_copy(&g->Z, &ONE_M);
}

static int fp_load(fp *r, const uint8_t *b)
{
    fp_from_bytes(r, b);
    return fp_cmp(r, &P) < 0 ? 0 : -1;
}

int p256_base(uint8_t out[64], const uint8_t scalar[32])
{
    pt g, r;
    fp x, y, zi;
    pt_base(&g);
    pt_mul(&r, scalar, &g);
    if (pt_is_inf(&r)) return -1;
    fp_inv(&x, &r.Z);
    fp_sqr(&x, &x);
    fp_mul(&x, &x, &r.X);
    fp_from_mont(&x, &x);
    fp_inv(&y, &r.Z);
    fp_sqr(&zi, &y);
    fp_mul(&zi, &zi, &y);
    fp_mul(&zi, &zi, &r.Y);
    fp_from_mont(&y, &zi);
    fp_to_bytes(out, &x);
    fp_to_bytes(out + 32, &y);
    return 0;
}

int p256_ecdh(uint8_t out[32], const uint8_t scalar[32], const uint8_t peer[64])
{
    pt q, r;
    fp x, y, xm, ym, lhs, rhs, x2, x3, ax, am, bm;
    fp zinv, nx;

    if (fp_load(&x, peer) != 0 || fp_load(&y, peer + 32) != 0) return -1;

    fp_to_mont(&xm, &x);
    fp_to_mont(&ym, &y);
    fp_to_mont(&am, &A);
    fp_to_mont(&bm, &B);

    fp_sqr(&lhs, &ym);
    fp_sqr(&x2, &xm);
    fp_mul(&x3, &x2, &xm);
    fp_mul(&ax, &am, &xm);
    fp_add(&rhs, &x3, &ax);
    fp_add(&rhs, &rhs, &bm);
    if (!fp_eq(&lhs, &rhs)) return -1;

    fp_copy(&q.X, &xm);
    fp_copy(&q.Y, &ym);
    fp_copy(&q.Z, &ONE_M);

    pt_mul(&r, scalar, &q);
    if (pt_is_inf(&r)) return -1;

    /* affine x = X / Z^2 */
    fp_inv(&zinv, &r.Z);
    fp_sqr(&nx, &zinv);
    fp_mul(&nx, &nx, &r.X);
    fp_from_mont(&nx, &nx);
    fp_to_bytes(out, &nx);
    return 0;
}
