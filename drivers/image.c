/* image.c - M52.3：浏览器缩略图解码器
 *
 * 只追求“网页里的图片能显示出来”，不是完整图像库：
 *   - JPEG：只支持 baseline（SOF0），用每个 8x8 块的 DC 系数生成缩略图，
 *     所以大图会呈现 1/8 分辨率的马赛克观感，但颜色和构图是真实照片；
 *   - PNG：8 位、非隔行，支持灰度/RGB/调色板/RGBA，完整 zlib inflate；
 *   - BMP：未压缩 24/32 位。
 * 不支持 progressive JPEG、16 位 PNG、GIF、WebP、SVG。
 */

#include "image.h"

#ifdef IMG_DEBUG
#include <stdio.h>
#define IDBG(...) fprintf(stderr, __VA_ARGS__)
#else
#define IDBG(...) ((void)0)
#endif

/* ---------------- 公共小工具 ---------------- */

static uint16_t img_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint32_t img_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint32_t img_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t img_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static int img_clamp8(int v)
{
    if (v < 0) return 0;
    if (v > 255) return 255;
    return v;
}

static uint32_t img_rgb(int r, int g, int b)
{
    return ((uint32_t)img_clamp8(r) << 16) |
           ((uint32_t)img_clamp8(g) << 8) |
           (uint32_t)img_clamp8(b);
}

static void img_thumb_size(int w, int h, int *tw, int *th)
{
    int nw = w, nh = h;
    if (nw < 1) nw = 1;
    if (nh < 1) nh = 1;
    if (nw > IMG_THUMB_MAX_W) {
        nh = (nh * IMG_THUMB_MAX_W) / nw;
        nw = IMG_THUMB_MAX_W;
    }
    if (nh > IMG_THUMB_MAX_H) {
        nw = (nw * IMG_THUMB_MAX_H) / nh;
        nh = IMG_THUMB_MAX_H;
    }
    if (nw < 1) nw = 1;
    if (nh < 1) nh = 1;
    *tw = nw;
    *th = nh;
}

/* ============================================================
 * JPEG baseline：Huffman + DC-only 缩略图
 * ============================================================ */

#define JPG_MAX_COMP    4
#define JPG_MAX_BLOCKS  262144
#define JPG_MAX_SYM     256

static int32_t s_jdc[JPG_MAX_COMP][JPG_MAX_BLOCKS];
static uint8_t s_jqdc_ok[JPG_MAX_COMP];
static uint16_t s_jqdc_val[JPG_MAX_COMP];

typedef struct {
    uint8_t vals[JPG_MAX_SYM];
    int nvals;
    uint16_t first[JPG_MAX_SYM];
    int first_idx[17];
    uint16_t maxcode[17];
    int count[17];
    int valid;
} jhuff_t;

static jhuff_t s_jhdc[4];
static jhuff_t s_jhac[4];

typedef struct {
    const uint8_t *p;
    uint32_t left;
    uint8_t cur;
    int bits;
    int err;
} jbit_t;

static int jbit(jbit_t *b, int *out)
{
    if (b->bits == 0) {
        uint8_t v;
        if (b->left == 0u) {
            b->err = 1;
            return -1;
        }
        v = *b->p++;
        --b->left;
        if (v == 0xFFu) {
            if (b->left == 0u || *b->p != 0x00u) {
                b->err = 1;
                return -1;
            }
            ++b->p;
            --b->left;
        }
        b->cur = v;
        b->bits = 8;
    }
    --b->bits;
    *out = (b->cur >> b->bits) & 1;
    return 0;
}

static int jreceive(jbit_t *b, int n)
{
    int v = 0;
    for (int i = 0; i < n; ++i) {
        int bit;
        if (jbit(b, &bit) != 0) return -1;
        v = (v << 1) | bit;
    }
    return v;
}

static int jextend(int v, int n)
{
    if (n == 0) return 0;
    if (v < (1 << (n - 1))) v -= (1 << n) - 1;
    return v;
}

static void jhuff_build(jhuff_t *h, const uint8_t *counts,
                        const uint8_t *vals, int nvals)
{
    int code = 0, k = 0;

    h->nvals = nvals;
    h->valid = 1;
    for (int i = 0; i < 17; ++i) {
        h->count[i] = 0;
        h->first_idx[i] = 0;
        h->maxcode[i] = 0xFFFFu;
    }
    for (int i = 1; i <= 16; ++i) h->count[i] = counts[i - 1];
    for (int i = 0; i < nvals; ++i) h->vals[i] = vals[i];

    for (int len = 1; len <= 16; ++len) {
        int cnt = h->count[len];
        h->first_idx[len] = k;
        h->first[len] = (uint16_t)code;
        for (int i = 0; i < cnt; ++i) {
            if (k < JPG_MAX_SYM) {
                h->vals[k] = vals[k];
                ++k;
            }
        }
        /* vals 已按顺序复制，这里只推进索引，不重复搬 */
        if (k > nvals) k = nvals;
        code += cnt;
        if (cnt > 0) h->maxcode[len] = (uint16_t)(code - 1);
        code <<= 1;
    }
    IDBG("huff n=%d c1=%d c2=%d c3=%d first2=%d max2=%d\n",
         nvals, h->count[1], h->count[2], h->count[3],
         h->nvals > 1 ? (int)h->first[2] : 0,
         h->nvals > 1 ? (int)h->maxcode[2] : 0);
    (void)h->first[0];
}

static int jhuff_decode(jbit_t *b, jhuff_t *h)
{
    int code = 0;
    if (h == 0 || !h->valid) return -1;
    for (int len = 1; len <= 16; ++len) {
        int bit;
        if (jbit(b, &bit) != 0) return -1;
        code = (code << 1) | bit;
        if (h->count[len] > 0 && code <= (int)h->maxcode[len]) {
            int idx = h->first_idx[len] + code - (int)h->first[len];
            if (idx < 0 || idx >= h->nvals) return -1;
            return h->vals[idx];
        }
    }
    return -1;
}

static int jpeg_restart(jbit_t *b, int expected)
{
    uint8_t m;
    b->bits = 0;
    if (b->left < 2u) return -1;
    while (b->left >= 2u && b->p[0] == 0xFFu && b->p[1] == 0xFFu) {
        ++b->p;
        --b->left;
    }
    if (b->left < 2u || b->p[0] != 0xFFu) return -1;
    m = b->p[1];
    b->p += 2;
    b->left -= 2u;
    if (m < 0xD0u || m > 0xD7u) return -1;
    return ((int)(m - 0xD0u) == expected) ? 0 : -1;
}

typedef struct {
    int id;
    int h, v;
    int tq;
    int bw, bh;       /* 存储用的分块网格，含右侧/底部填充块 */
    int dw, dh;       /* 实际显示用的分块网格 */
    int scan_td, scan_ta;
    int pred;
} jcomp_t;

typedef struct {
    const uint8_t *data;
    uint32_t len;
    int width, height;
    int ncomp;
    int hmax, vmax;
    int restart;
    jcomp_t comp[JPG_MAX_COMP];
    int mcu_cols, mcu_rows;
} jpeg_t;

static int jpeg_parse_dqt(jpeg_t *j, const uint8_t *p, int seglen, int start)
{
    int q = start;
    int end = start + seglen - 2;
    while (q + 1 < end) {
        int pq = p[q] >> 4;
        int tq = p[q] & 15;
        ++q;
        if (tq < 0 || tq >= 4) return -1;
        if (pq == 0) {
            if (q + 64 > end) return -1;
            s_jqdc_val[tq] = p[q];       /* zigzag 第 0 个就是 DC */
            s_jqdc_ok[tq] = 1;
            q += 64;
        } else if (pq == 1) {
            if (q + 128 > end) return -1;
            s_jqdc_val[tq] = img_be16(p + q);
            s_jqdc_ok[tq] = 1;
            q += 128;
        } else {
            return -1;
        }
    }
    (void)j;
    return 0;
}

static int jpeg_parse_dht(jpeg_t *j, const uint8_t *p, int seglen, int start)
{
    int q = start;
    int end = start + seglen - 2;
    while (q + 17 <= end) {
        int tc = p[q] >> 4;
        int th = p[q] & 15;
        int n = 0;
        uint8_t counts[16];
        ++q;
        for (int i = 0; i < 16; ++i) {
            counts[i] = p[q + i];
            n += counts[i];
        }
        q += 16;
        if (n <= 0 || n > JPG_MAX_SYM || q + n > end) return -1;
        if (th < 0 || th >= 4) return -1;
        IDBG("jpeg dht tc=%d th=%d n=%d\n", tc, th, n);
        if (tc == 0) jhuff_build(&s_jhdc[th], counts, p + q, n);
        else if (tc == 1) jhuff_build(&s_jhac[th], counts, p + q, n);
        else return -1;
        q += n;
    }
    (void)j;
    return 0;
}

static int jpeg_parse_sof(jpeg_t *j, const uint8_t *p, int seglen, int start)
{
    int q = start;
    int end = start + seglen - 2;
    int precision, h, w, n;

    if (q + 6 > end) return -1;
    precision = p[q];
    h = img_be16(p + q + 1);
    w = img_be16(p + q + 3);
    n = p[q + 5];
    q += 6;
    if (precision != 8 || w <= 0 || h <= 0 || n < 1 || n > JPG_MAX_COMP) return -1;
    if (n != 1 && n != 3) return -1;
    j->width = w;
    j->height = h;
    j->ncomp = n;
    IDBG("jpeg sof %dx%d n=%d\n", w, h, n);
    j->hmax = 1;
    j->vmax = 1;
    for (int i = 0; i < n; ++i) {
        if (q + 3 > end) return -1;
        j->comp[i].id = p[q];
        j->comp[i].h = p[q + 1] >> 4;
        j->comp[i].v = p[q + 1] & 15;
        j->comp[i].tq = p[q + 2];
        j->comp[i].scan_td = 0;
        j->comp[i].scan_ta = 0;
        j->comp[i].pred = 0;
        if (j->comp[i].h < 1 || j->comp[i].v < 1 ||
            j->comp[i].h > 4 || j->comp[i].v > 4 ||
            j->comp[i].tq < 0 || j->comp[i].tq >= 4) return -1;
        if (j->comp[i].h > j->hmax) j->hmax = j->comp[i].h;
        if (j->comp[i].v > j->vmax) j->vmax = j->comp[i].v;
        q += 3;
    }
    j->mcu_cols = (w + 8 * j->hmax - 1) / (8 * j->hmax);
    j->mcu_rows = (h + 8 * j->vmax - 1) / (8 * j->vmax);
    for (int i = 0; i < n; ++i) {
        jcomp_t *c = &j->comp[i];
        c->bw = j->mcu_cols * c->h;
        c->bh = j->mcu_rows * c->v;
        c->dw = (w * c->h + 8 * j->hmax - 1) / (8 * j->hmax);
        c->dh = (h * c->v + 8 * j->vmax - 1) / (8 * j->vmax);
        if (c->bw <= 0 || c->bh <= 0 ||
            (uint64_t)c->bw * (uint64_t)c->bh > JPG_MAX_BLOCKS) return -1;
    }
    return 0;
}

static int jpeg_decode_block(jpeg_t *j, jbit_t *b, int ci, int bx, int by)
{
    jcomp_t *c = &j->comp[ci];
    int t = jhuff_decode(b, &s_jhdc[c->scan_td]);
    int diff, k = 1;

    if (t < 0 || t > 11) {
        IDBG("jpeg dc huff failed t=%d td=%d\n", t, c->scan_td);
        return -1;
    }
    if (t > 0) {
        int v = jreceive(b, t);
        if (v < 0) {
            IDBG("jpeg dc bits failed\n");
            return -1;
        }
        diff = jextend(v, t);
    } else {
        diff = 0;
    }
    c->pred += diff;
    if (s_jqdc_ok[c->tq] == 0) {
        IDBG("jpeg no qdc\n");
        return -1;
    }

    if (bx >= 0 && bx < c->bw && by >= 0 && by < c->bh) {
        s_jdc[ci][by * c->bw + bx] = c->pred * (int)s_jqdc_val[c->tq];
    }

    /* AC 系数不参与缩略图，但必须按位流完整走完 */
    while (k < 64) {
        int rs = jhuff_decode(b, &s_jhac[c->scan_ta]);
        int s, r;
        if (rs < 0) {
            IDBG("jpeg ac huff failed k=%d ta=%d\n", k, c->scan_ta);
            return -1;
        }
        s = rs & 15;
        r = rs >> 4;
        if (s == 0) {
            if (r == 15) {
                k += 16;
                continue;
            }
            break;
        }
        k += r;
        if (k >= 64) break;
        if (jreceive(b, s) < 0) return -1;
        ++k;
    }
    (void)j;
    return 0;
}

static int jpeg_decode_scan(jpeg_t *j, const uint8_t *p, uint32_t len,
                            int seglen, int start)
{
    int q = start;
    int end = start + seglen - 2;
    int ns, scan_ci[4], scan_td[4], scan_ta[4];
    jbit_t b;
    int mcu_count = 0;

    if (q + 1 > end) return -1;
    ns = p[q++];
    if (ns < 1 || ns > 4) return -1;
    for (int i = 0; i < ns; ++i) {
        int id, found = -1;
        if (q + 2 > end) return -1;
        id = p[q];
        for (int c = 0; c < j->ncomp; ++c) {
            if (j->comp[c].id == id) { found = c; break; }
        }
        if (found < 0) return -1;
        scan_ci[i] = found;
        scan_td[i] = p[q + 1] >> 4;
        scan_ta[i] = p[q + 1] & 15;
        j->comp[found].scan_td = scan_td[i];
        j->comp[found].scan_ta = scan_ta[i];
        q += 2;
    }
    if (q + 3 > end) return -1;
    /* Ss/Se/AhAl 必须是 baseline 0/63/0 */
    if (p[q] != 0 || p[q + 1] != 63 || p[q + 2] != 0) return -1;
    q += 3;

    b.p = p + (uint32_t)end;
    b.left = len - (uint32_t)end;
    IDBG("jpeg scan ent left=%u bytes=%02x %02x %02x %02x\n", b.left,
         b.left > 0 ? b.p[0] : 0, b.left > 1 ? b.p[1] : 0,
         b.left > 2 ? b.p[2] : 0, b.left > 3 ? b.p[3] : 0);
    b.bits = 0;
    b.cur = 0;
    b.err = 0;
    for (int i = 0; i < j->ncomp; ++i) j->comp[i].pred = 0;

    if (ns == 1) {
        jcomp_t *c = &j->comp[scan_ci[0]];
        for (int by = 0; by < c->bh; ++by) {
            for (int bx = 0; bx < c->bw; ++bx) {
                if (jpeg_decode_block(j, &b, scan_ci[0], bx, by) != 0) return -1;
                ++mcu_count;
                if (j->restart > 0 && (mcu_count % j->restart) == 0) {
                    if (jpeg_restart(&b, (mcu_count / j->restart - 1) & 7) != 0) return -1;
                    c->pred = 0;
                }
            }
        }
    } else {
        for (int my = 0; my < j->mcu_rows; ++my) {
            for (int mx = 0; mx < j->mcu_cols; ++mx) {
                for (int si = 0; si < ns; ++si) {
                    jcomp_t *c = &j->comp[scan_ci[si]];
                    for (int vy = 0; vy < c->v; ++vy) {
                        for (int hx = 0; hx < c->h; ++hx) {
                            int bx = mx * c->h + hx;
                            int by = my * c->v + vy;
                            if (jpeg_decode_block(j, &b, scan_ci[si], bx, by) != 0) return -1;
                        }
                    }
                }
                ++mcu_count;
                if (j->restart > 0 && (mcu_count % j->restart) == 0) {
                    if (jpeg_restart(&b, (mcu_count / j->restart - 1) & 7) != 0) return -1;
                    for (int si = 0; si < ns; ++si) j->comp[scan_ci[si]].pred = 0;
                }
            }
        }
    }
    return 0;
}

static int jpeg_render(jpeg_t *j, uint32_t *out, int *out_w, int *out_h)
{
    int tw, th;
    int ycomp = 0;
    img_thumb_size(j->width, j->height, &tw, &th);
    *out_w = tw;
    *out_h = th;

    for (int y = 0; y < th; ++y) {
        int sy = (int)((uint64_t)(uint32_t)y * (uint64_t)j->height / (uint64_t)th);
        for (int x = 0; x < tw; ++x) {
            int sx = (int)((uint64_t)(uint32_t)x * (uint64_t)j->width / (uint64_t)tw);
            jcomp_t *yc = &j->comp[ycomp];
            int ybx = (int)((uint64_t)(uint32_t)sx * (uint64_t)yc->dw / (uint64_t)j->width);
            int yby = (int)((uint64_t)(uint32_t)sy * (uint64_t)yc->dh / (uint64_t)j->height);
            int yy, cb = 128, cr = 128;
            if (ybx >= yc->bw) ybx = yc->bw - 1;
            if (yby >= yc->bh) yby = yc->bh - 1;
            yy = (int)(s_jdc[ycomp][yby * yc->bw + ybx] / 8) + 128;
            if (j->ncomp >= 3) {
                for (int ci = 1; ci <= 2; ++ci) {
                    jcomp_t *cc = &j->comp[ci];
                    int bx = (int)((uint64_t)(uint32_t)sx * (uint64_t)cc->dw / (uint64_t)j->width);
                    int by = (int)((uint64_t)(uint32_t)sy * (uint64_t)cc->dh / (uint64_t)j->height);
                    if (bx >= cc->bw) bx = cc->bw - 1;
                    if (by >= cc->bh) by = cc->bh - 1;
                    int v = (int)(s_jdc[ci][by * cc->bw + bx] / 8) + 128;
                    if (ci == 1) cb = v; else cr = v;
                }
            }
            {
                int r = yy + ((cr - 128) * 179) / 128;
                int g = yy - ((cb - 128) * 44) / 128 - ((cr - 128) * 91) / 128;
                int b = yy + ((cb - 128) * 227) / 128;
                out[y * IMG_THUMB_MAX_W + x] = img_rgb(r, g, b);
            }
        }
    }
    return 0;
}

static int decode_jpeg(const uint8_t *data, uint32_t len,
                       uint32_t *out, int *out_w, int *out_h)
{
    uint32_t p;
    jpeg_t *j;
    static jpeg_t jpg;

    if (len < 2u || data[0] != 0xFFu || data[1] != 0xD8u) return -1;
    j = &jpg;
    j->data = data;
    j->len = len;
    j->width = j->height = 0;
    j->ncomp = 0;
    j->hmax = j->vmax = 1;
    j->restart = 0;
    for (int i = 0; i < 4; ++i) {
        s_jhdc[i].valid = 0;
        s_jhac[i].valid = 0;
        s_jqdc_ok[i] = 0;
    }

    p = 2u;
    while (p + 1u < len) {
        uint8_t m;
        int seglen;

        if (data[p] != 0xFFu) {
            ++p;
            continue;
        }
        while (p < len && data[p] == 0xFFu) ++p;
        if (p >= len) break;
        m = data[p++];

        if (m == 0xD8u || m == 0xD9u ||
            (m >= 0xD0u && m <= 0xD7u) || m == 0x01u) {
            continue;
        }
        if (p + 2u > len) return -1;
        seglen = img_be16(data + p);
        if (seglen < 2 || p + (uint32_t)seglen > len) return -1;

        if (m == 0xDBu) {
            if (jpeg_parse_dqt(j, data, seglen, (int)p + 2) != 0) return -1;
        } else if (m == 0xC4u) {
            if (jpeg_parse_dht(j, data, seglen, (int)p + 2) != 0) return -1;
        } else if (m == 0xC0u) {
            if (jpeg_parse_sof(j, data, seglen, (int)p + 2) != 0) return -1;
        } else if (m == 0xC2u) {
            return -1;       /* progressive：不支持 */
        } else if (m == 0xDDu) {
            if (seglen < 4) return -1;
            j->restart = img_be16(data + p + 2);
        } else if (m == 0xDAu) {
            if (j->width <= 0 || j->ncomp <= 0) return -1;
            IDBG("jpeg sos seglen=%d\n", seglen);
            if (jpeg_decode_scan(j, data, len, seglen, (int)p + 2) != 0) {
                IDBG("jpeg scan failed\n");
                return -1;
            }
            IDBG("jpeg scan ok\n");
            return jpeg_render(j, out, out_w, out_h);
        }
        p += (uint32_t)seglen;
    }
    return -1;
}

/* ============================================================
 * PNG：8 位非隔行 + zlib inflate
 * ============================================================ */

#define PNG_MAX_W 800
#define PNG_MAX_H 600
#define PNG_RAW_MAX (PNG_MAX_W * PNG_MAX_H * 4 + PNG_MAX_H)
#define PNG_Z_MAX (1024u * 1024u)

static uint8_t s_png_z[PNG_Z_MAX];
static uint8_t s_png_raw[PNG_RAW_MAX];
static uint8_t s_png_pal[256][4];
static int s_png_pal_n;

typedef struct {
    const uint8_t *p;
    uint32_t left;
    uint32_t bits;
    int nbits;
    int err;
} zbit_t;

static int zget(zbit_t *b, int n)
{
    int v;
    while (b->nbits < n) {
        if (b->left == 0u) {
            b->err = 1;
            return 0;
        }
        b->bits |= (uint32_t)(*b->p++) << b->nbits;
        --b->left;
        b->nbits += 8;
    }
    v = (int)(b->bits & ((1u << n) - 1u));
    b->bits >>= n;
    b->nbits -= n;
    return v;
}

static void zalign(zbit_t *b)
{
    b->bits = 0u;
    b->nbits = 0;
}

typedef struct {
    int count[16];
    int symbol[288];
    int n;
} zhuff_t;

static void zhuff_build(zhuff_t *h, const uint8_t *lens, int n)
{
    int offs[16];
    int sum = 0;
    for (int i = 0; i < 16; ++i) h->count[i] = 0;
    for (int i = 0; i < n; ++i) {
        if (lens[i] > 15) { h->n = 0; return; }
        if (lens[i] > 0) ++h->count[lens[i]];
    }
    offs[0] = 0;
    for (int i = 1; i < 16; ++i) {
        offs[i] = offs[i - 1] + h->count[i - 1];
        sum += h->count[i];
    }
    sum += h->count[0];
    h->n = n;
    for (int i = 0; i < n; ++i) {
        if (lens[i] > 0) h->symbol[offs[lens[i]]++] = i;
    }
    (void)sum;
}

static int zhuff_decode(zbit_t *b, const zhuff_t *h)
{
    int code = 0, first = 0, index = 0;
    if (h->n <= 0) return -1;
    for (int len = 1; len <= 15; ++len) {
        code |= zget(b, 1);
        int count = h->count[len];
        if (code - first < count) {
            int idx = index + code - first;
            if (idx < 0 || idx >= h->n) return -1;
            return h->symbol[idx];
        }
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return -1;
}

static const int s_len_base[29] = {
    3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,
    35,43,51,59,67,83,99,115,131,163,195,227,258
};
static const int s_len_ext[29] = {
    0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,
    3,3,3,3,4,4,4,4,5,5,5,5,0
};
static const int s_dist_base[30] = {
    1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,
    257,385,513,769,1025,1537,2049,3073,4097,6145,
    8193,12289,16385,24577
};
static const int s_dist_ext[30] = {
    0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,
    7,7,8,8,9,9,10,10,11,11,12,12,13,13
};

static int zbuild_fixed(zhuff_t *lit, zhuff_t *dist)
{
    uint8_t lens[288];
    for (int i = 0; i < 144; ++i) lens[i] = 8;
    for (int i = 144; i < 256; ++i) lens[i] = 9;
    for (int i = 256; i < 280; ++i) lens[i] = 7;
    for (int i = 280; i < 288; ++i) lens[i] = 8;
    zhuff_build(lit, lens, 288);
    for (int i = 0; i < 32; ++i) lens[i] = 5;
    zhuff_build(dist, lens, 32);
    return 0;
}

static int zbuild_dynamic(zbit_t *b, zhuff_t *lit, zhuff_t *dist)
{
    static const int order[19] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};
    uint8_t clen[19];
    uint8_t lens[320];
    zhuff_t cl;
    int hlit, hdist, hclen, n, i;

    hlit = zget(b, 5) + 257;
    hdist = zget(b, 5) + 1;
    hclen = zget(b, 4) + 4;
    if (hlit > 286 || hdist > 30) return -1;
    for (i = 0; i < 19; ++i) clen[i] = 0;
    for (i = 0; i < hclen; ++i) clen[order[i]] = (uint8_t)zget(b, 3);
    zhuff_build(&cl, clen, 19);
    if (cl.n <= 0) return -1;

    n = 0;
    while (n < hlit + hdist) {
        int sym = zhuff_decode(b, &cl);
        if (sym < 0) return -1;
        if (sym < 16) {
            lens[n++] = (uint8_t)sym;
        } else {
            int rep, val = 0;
            if (sym == 16) {
                if (n == 0) return -1;
                val = lens[n - 1];
                rep = 3 + zget(b, 2);
            } else if (sym == 17) {
                rep = 3 + zget(b, 3);
            } else {
                rep = 11 + zget(b, 7);
            }
            if (n + rep > hlit + hdist) return -1;
            while (rep-- > 0) lens[n++] = (uint8_t)val;
        }
    }
    zhuff_build(lit, lens, hlit);
    zhuff_build(dist, lens + hlit, hdist);
    return (lit->n > 0 && dist->n > 0) ? 0 : -1;
}

static int zinflate_blocks(const uint8_t *src, uint32_t slen,
                           uint8_t *dst, uint32_t cap, uint32_t *out_len)
{
    zbit_t b;
    uint32_t pos = 0;
    int final = 0;
    zhuff_t lit, dist;

    b.p = src;
    b.left = slen;
    b.bits = 0;
    b.nbits = 0;
    b.err = 0;

    while (!final && !b.err) {
        int type;
        final = zget(&b, 1);
        type = zget(&b, 2);
        if (type == 0) {
            uint32_t len, nlen;
            zalign(&b);
            if (b.left < 4u) return -1;
            len = (uint32_t)b.p[0] | ((uint32_t)b.p[1] << 8);
            nlen = (uint32_t)b.p[2] | ((uint32_t)b.p[3] << 8);
            b.p += 4;
            b.left -= 4u;
            if ((len ^ 0xFFFFu) != nlen) return -1;
            if (b.left < len || pos + len > cap) return -1;
            for (uint32_t i = 0; i < len; ++i) dst[pos++] = b.p[i];
            b.p += len;
            b.left -= len;
        } else if (type == 1 || type == 2) {
            int sym;
            if (type == 1) {
                zbuild_fixed(&lit, &dist);
            } else {
                if (zbuild_dynamic(&b, &lit, &dist) != 0) return -1;
            }
            while (1) {
                sym = zhuff_decode(&b, &lit);
                if (sym < 0) return -1;
                if (sym < 256) {
                    if (pos >= cap) return -1;
                    dst[pos++] = (uint8_t)sym;
                } else if (sym == 256) {
                    break;
                } else {
                    int li = sym - 257;
                    int length, dsym, distance;
                    if (li < 0 || li >= 29) return -1;
                    length = s_len_base[li] + zget(&b, s_len_ext[li]);
                    dsym = zhuff_decode(&b, &dist);
                    if (dsym < 0 || dsym >= 30) return -1;
                    distance = s_dist_base[dsym] + zget(&b, s_dist_ext[dsym]);
                    if ((uint32_t)distance > pos || pos + (uint32_t)length > cap) return -1;
                    for (int k = 0; k < length; ++k) {
                        dst[pos] = dst[pos - (uint32_t)distance];
                        ++pos;
                    }
                }
            }
        } else {
            return -1;
        }
    }
    *out_len = pos;
    return b.err ? -1 : 0;
}

static int png_unfilter(uint8_t *raw, int w, int h, int bpp, int stride)
{
    for (int y = 0; y < h; ++y) {
        uint8_t *row = raw + (uint32_t)y * (uint32_t)(stride + 1);
        uint8_t f = row[0];
        uint8_t *cur = row + 1;
        uint8_t *prev = (y > 0) ? raw + (uint32_t)(y - 1) * (uint32_t)(stride + 1) + 1 : 0;
        for (int x = 0; x < stride; ++x) {
            int a = (x >= bpp) ? cur[x - bpp] : 0;
            int bb = prev ? prev[x] : 0;
            int c = (prev && x >= bpp) ? prev[x - bpp] : 0;
            int v = cur[x];
            if (f == 1) v += a;
            else if (f == 2) v += bb;
            else if (f == 3) v += (a + bb) / 2;
            else if (f == 4) {
                int pp = a + bb - c;
                int pa = pp >= a ? pp - a : a - pp;
                int pb = pp >= bb ? pp - bb : bb - pp;
                int pc = pp >= c ? pp - c : c - pp;
                if (pa <= pb && pa <= pc) v += a;
                else if (pb <= pc) v += bb;
                else v += c;
            } else if (f != 0) {
                return -1;
            }
            cur[x] = (uint8_t)v;
        }
    }
    (void)w;
    return 0;
}

static int decode_png(const uint8_t *data, uint32_t len,
                      uint32_t *out, int *out_w, int *out_h)
{
    uint32_t p = 8u;
    int w = 0, h = 0, depth = 0, ctype = 0, interlace = 0;
    int bpp = 0, stride, raw_need;
    uint32_t zlen = 0, raw_len = 0;
    int got_ihdr = 0;

    s_png_pal_n = 0;
    IDBG("png enter len=%u\n", len);
    while (p + 12u <= len) {
        uint32_t clen = img_be32(data + p);
        uint8_t type[5];
        if (p + 12u + clen > len) return -1;
        type[0] = data[p + 4]; type[1] = data[p + 5];
        type[2] = data[p + 6]; type[3] = data[p + 7]; type[4] = 0;
        IDBG("png chunk %s len=%u p=%u\n", type, clen, p);
        if (type[0] == 'I' && type[1] == 'H' && type[2] == 'D' && type[3] == 'R') {
            if (clen < 13u) return -1;
            w = (int)img_be32(data + p + 8);
            h = (int)img_be32(data + p + 12);
            depth = data[p + 16];
            ctype = data[p + 17];
            interlace = data[p + 20];
            if (w <= 0 || h <= 0 || w > PNG_MAX_W || h > PNG_MAX_H ||
                depth != 8 || interlace != 0) return -1;
            IDBG("png %dx%d depth=%d ctype=%d\n", w, h, depth, ctype);
            got_ihdr = 1;
        } else if (type[0] == 'P' && type[1] == 'L' && type[2] == 'T' && type[3] == 'E') {
            int n = (int)(clen / 3u);
            if (n > 256) n = 256;
            for (int i = 0; i < n; ++i) {
                s_png_pal[i][0] = data[p + 8 + i * 3];
                s_png_pal[i][1] = data[p + 9 + i * 3];
                s_png_pal[i][2] = data[p + 10 + i * 3];
                s_png_pal[i][3] = 255;
            }
            s_png_pal_n = n;
        } else if (type[0] == 't' && type[1] == 'R' && type[2] == 'N' && type[3] == 'S') {
            for (uint32_t i = 0; i < clen && i < 256u; ++i) {
                s_png_pal[i][3] = data[p + 8 + i];
            }
        } else if (type[0] == 'I' && type[1] == 'D' && type[2] == 'A' && type[3] == 'T') {
            if (zlen + clen > PNG_Z_MAX) return -1;
            for (uint32_t i = 0; i < clen; ++i) s_png_z[zlen++] = data[p + 8 + i];
        }
        p += 12u + clen;
    }
    if (!got_ihdr || zlen < 2u) return -1;
    IDBG("png zlen=%u\n", zlen);

    if (ctype == 0) bpp = 1;
    else if (ctype == 2) bpp = 3;
    else if (ctype == 3) bpp = 1;
    else if (ctype == 4) bpp = 2;
    else if (ctype == 6) bpp = 4;
    else return -1;
    if (ctype == 3 && s_png_pal_n <= 0) return -1;

    stride = w * bpp;
    raw_need = h * (stride + 1);
    if (raw_need <= 0 || raw_need > PNG_RAW_MAX) return -1;

    /* zlib 头：CMF/FLG，跳过 */
    if (zinflate_blocks(s_png_z + 2, zlen - 2, s_png_raw,
                        (uint32_t)raw_need, &raw_len) != 0) {
        IDBG("png inflate failed\n");
        return -1;
    }
    IDBG("png raw=%u need=%d\n", raw_len, raw_need);
    if ((int)raw_len != raw_need) return -1;
    if (png_unfilter(s_png_raw, w, h, bpp, stride) != 0) {
        IDBG("png unfilter failed\n");
        return -1;
    }

    {
        int tw, th;
        img_thumb_size(w, h, &tw, &th);
        *out_w = tw;
        *out_h = th;
        for (int y = 0; y < th; ++y) {
            int sy = (int)((uint64_t)(uint32_t)y * (uint64_t)h / (uint64_t)th);
            const uint8_t *row = s_png_raw + (uint32_t)sy * (uint32_t)(stride + 1) + 1;
            for (int x = 0; x < tw; ++x) {
                int sx = (int)((uint64_t)(uint32_t)x * (uint64_t)w / (uint64_t)tw);
                int r, g, b, a = 255;
                if (ctype == 0 || ctype == 4) {
                    int v = row[sx * bpp];
                    r = g = b = v;
                    if (ctype == 4) a = row[sx * bpp + 1];
                } else if (ctype == 2) {
                    r = row[sx * 3];
                    g = row[sx * 3 + 1];
                    b = row[sx * 3 + 2];
                } else if (ctype == 6) {
                    r = row[sx * 4];
                    g = row[sx * 4 + 1];
                    b = row[sx * 4 + 2];
                    a = row[sx * 4 + 3];
                } else {
                    int idx = row[sx];
                    r = s_png_pal[idx][0];
                    g = s_png_pal[idx][1];
                    b = s_png_pal[idx][2];
                    a = s_png_pal[idx][3];
                }
                if (a < 255) {
                    r = (r * a + 0x1B * (255 - a)) / 255;
                    g = (g * a + 0x1D * (255 - a)) / 255;
                    b = (b * a + 0x23 * (255 - a)) / 255;
                }
                out[y * IMG_THUMB_MAX_W + x] = img_rgb(r, g, b);
            }
        }
    }
    return 0;
}

/* ============================================================
 * BMP：未压缩 24/32 位
 * ============================================================ */

static int decode_bmp(const uint8_t *data, uint32_t len,
                      uint32_t *out, int *out_w, int *out_h)
{
    uint32_t off, hdr;
    int w, h, bpp, topdown = 0;
    int tw, th;

    if (len < 54u || data[0] != 'B' || data[1] != 'M') return -1;
    off = img_le32(data + 10);
    hdr = img_le32(data + 14);
    if (hdr < 40u) return -1;
    w = (int)img_le32(data + 18);
    h = (int)img_le32(data + 22);
    bpp = (int)img_le16(data + 28);
    IDBG("bmp off=%u hdr=%u w=%d h=%d bpp=%d len=%u\n", off, hdr, w, h, bpp, len);
    if (h < 0) { h = -h; topdown = 1; }
    if (w <= 0 || h <= 0 || (bpp != 24 && bpp != 32)) return -1;
    if (w > PNG_MAX_W || h > PNG_MAX_H) return -1;
    int stride = ((w * bpp / 8) + 3) & ~3;
    if (off + (uint32_t)stride * (uint32_t)h > len) return -1;

    img_thumb_size(w, h, &tw, &th);
    *out_w = tw; *out_h = th;
    for (int y = 0; y < th; ++y) {
        int sy = (int)((uint64_t)(uint32_t)y * (uint64_t)h / (uint64_t)th);
        int ry = topdown ? sy : (h - 1 - sy);
        const uint8_t *row = data + off + (uint32_t)ry * (uint32_t)stride;
        for (int x = 0; x < tw; ++x) {
            int sx = (int)((uint64_t)(uint32_t)x * (uint64_t)w / (uint64_t)tw);
            const uint8_t *px = row + sx * (bpp / 8);
            out[y * IMG_THUMB_MAX_W + x] = img_rgb(px[2], px[1], px[0]);
        }
    }
    return 0;
}

/* ============================================================ */

int img_make_thumb(const uint8_t *data, uint32_t len,
                   uint32_t *out, int *out_w, int *out_h)
{
    if (data == 0 || out == 0 || out_w == 0 || out_h == 0) return -1;
    if (len >= 2u && data[0] == 0xFFu && data[1] == 0xD8u) {
        return decode_jpeg(data, len, out, out_w, out_h);
    }
    if (len >= 8u && data[0] == 0x89u && data[1] == 'P' && data[2] == 'N' &&
        data[3] == 'G') {
        return decode_png(data, len, out, out_w, out_h);
    }
    if (len >= 2u && data[0] == 'B' && data[1] == 'M') {
        return decode_bmp(data, len, out, out_w, out_h);
    }
    return -1;
}
