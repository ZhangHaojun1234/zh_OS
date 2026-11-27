/* rfb.c - M52: RFB 3.8 client for the remote Edge proof of concept.
 *
 * Scope is deliberately small: security None, 32bpp little-endian truecolor,
 * Raw and CopyRect rectangles, one 640x480 framebuffer.  This is enough to
 * bring a real desktop browser into zh_OS over the QEMU/VBox NAT link.
 */

#include "rfb.h"

#include <stdint.h>

#include "http.h"

#define RFB_TIMEOUT 10000u

static int g_connected;
static uint16_t g_width = RFB_WIDTH;
static uint16_t g_height = RFB_HEIGHT;
static uint32_t g_fb[RFB_WIDTH * RFB_HEIGHT];
static uint8_t g_row[RFB_WIDTH * 4];
static char g_status[72] = "remote Edge idle";
static int g_error;
static uint32_t g_update_seq;

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8u) | (uint16_t)p[1]);
}

static uint32_t rd32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24u) | ((uint32_t)p[1] << 16u) |
           ((uint32_t)p[2] << 8u) | (uint32_t)p[3];
}

static void wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8u);
    p[1] = (uint8_t)(v & 0xFFu);
}

static int recv_exact(uint8_t *buf, uint32_t len, uint32_t timeout_ms)
{
    while (len != 0u) {
        int n = http_net_recv(buf, len, timeout_ms);
        if (n <= 0) {
            return -1;
        }
        buf += (uint32_t)n;
        len -= (uint32_t)n;
    }
    return 0;
}

static int send_bytes(const uint8_t *buf, uint32_t len)
{
    return http_net_send(buf, len);
}

static int fail(const char *msg)
{
    g_error = 1;
    g_connected = 0;
    net_tcp_close();
    for (uint32_t i = 0u; msg[i] != '\0' && i + 1u < sizeof(g_status); ++i) {
        g_status[i] = msg[i];
    }
    return -1;
}

static int send_set_pixel_format(void)
{
    uint8_t p[20];
    for (uint32_t i = 0u; i < sizeof(p); ++i) {
        p[i] = 0u;
    }
    p[0] = 0u;          /* SetPixelFormat */
    p[4] = 32u;         /* bits per pixel */
    p[5] = 24u;         /* depth */
    p[6] = 0u;          /* little endian */
    p[7] = 1u;          /* true color */
    wr16(p + 8, 255u);  /* red max */
    wr16(p + 10, 255u); /* green max */
    wr16(p + 12, 255u); /* blue max */
    p[14] = 16u;        /* red shift */
    p[15] = 8u;         /* green shift */
    p[16] = 0u;         /* blue shift */
    return send_bytes(p, sizeof(p));
}

static int send_raw_encodings(void)
{
    uint8_t p[8];
    p[0] = 2u;          /* SetEncodings */
    p[1] = 0u;
    wr16(p + 2, 1u);    /* one encoding */
    p[4] = 0u;          /* Raw */
    p[5] = 0u;
    p[6] = 0u;
    p[7] = 0u;
    return send_bytes(p, sizeof(p));
}

static int read_server_init(void)
{
    uint8_t init[24];
    uint32_t name_len;
    uint32_t done = 0u;

    if (recv_exact(init, sizeof(init), RFB_TIMEOUT) != 0) {
        return fail("ServerInit read failed");
    }
    g_width = rd16(init + 0);
    g_height = rd16(init + 2);
    if (g_width == 0u || g_height == 0u ||
        g_width > RFB_WIDTH || g_height > RFB_HEIGHT) {
        return fail("unsupported remote size");
    }
    name_len = rd32(init + 20);
    while (done < name_len) {
        uint8_t chunk[32];
        uint32_t n = name_len - done;
        if (n > sizeof(chunk)) n = sizeof(chunk);
        if (recv_exact(chunk, n, RFB_TIMEOUT) != 0) {
            return fail("ServerInit name read failed");
        }
        done += n;
    }
    g_status[0] = 'R'; g_status[1] = 'F'; g_status[2] = 'B'; g_status[3] = ' ';
    g_status[4] = (char)('0' + (g_width / 100u) % 10u);
    g_status[5] = (char)('0' + (g_width / 10u) % 10u);
    g_status[6] = (char)('0' + g_width % 10u);
    g_status[7] = 'x';
    g_status[8] = (char)('0' + (g_height / 100u) % 10u);
    g_status[9] = (char)('0' + (g_height / 10u) % 10u);
    g_status[10] = (char)('0' + g_height % 10u);
    g_status[11] = '\0';
    return 0;
}

int rfb_connect(const char *host, uint16_t port, uint32_t timeout_ms)
{
    uint8_t ver[12];
    uint8_t tmp[4];
    uint8_t ntypes;
    uint8_t security = 0u;
    int rc;

    g_connected = 0;
    g_error = 0;
    g_width = RFB_WIDTH;
    g_height = RFB_HEIGHT;

    rc = net_tcp_open(host, port, timeout_ms);
    if (rc != 0) {
        if (rc == -2) return fail("TCP: DNS failed");
        if (rc == -3) return fail("TCP: ARP failed");
        return fail("TCP connect failed");
    }

    if (recv_exact(ver, sizeof(ver), RFB_TIMEOUT) != 0) {
        return fail("RFB greeting read failed");
    }
    /* Server must offer 3.8 (or any 3.x that supports 3.8 negotiation). */
    if (ver[0] != 'R' || ver[1] != 'F' || ver[2] != 'B') {
        return fail("not an RFB server");
    }
    if (send_bytes((const uint8_t *)"RFB 003.008\n", 12u) != 0) {
        return fail("RFB version send failed");
    }

    if (recv_exact(&ntypes, 1u, RFB_TIMEOUT) != 0 || ntypes == 0u) {
        return fail("RFB security list failed");
    }
    for (uint8_t i = 0u; i < ntypes; ++i) {
        uint8_t t;
        if (recv_exact(&t, 1u, RFB_TIMEOUT) != 0) {
            return fail("RFB security list failed");
        }
        if (t == 1u) security = 1u;   /* None */
        if (t == 2u && security == 0u) security = 2u; /* VNC auth fallback unsupported */
    }
    if (security != 1u) {
        return fail("RFB: server needs unsupported security");
    }
    tmp[0] = 1u;
    if (send_bytes(tmp, 1u) != 0) {
        return fail("RFB security choice failed");
    }
    if (recv_exact(tmp, 4u, RFB_TIMEOUT) != 0) {
        return fail("RFB security result read failed");
    }
    if (rd32(tmp) != 0u) {
        return fail("RFB security rejected");
    }

    tmp[0] = 1u;   /* shared */
    if (send_bytes(tmp, 1u) != 0) {
        return fail("RFB ClientInit failed");
    }
    if (read_server_init() != 0) {
        return g_error ? -1 : 0;
    }
    if (send_set_pixel_format() != 0) {
        return fail("RFB SetPixelFormat failed");
    }
    if (send_raw_encodings() != 0) {
        return fail("RFB SetEncodings failed");
    }

    g_connected = 1;
    return 0;
}

void rfb_close(void)
{
    net_tcp_close();
    g_connected = 0;
    g_status[0] = 'R'; g_status[1] = 'F'; g_status[2] = 'B'; g_status[3] = ' ';
    g_status[4] = 'c'; g_status[5] = 'l'; g_status[6] = 'o'; g_status[7] = 's';
    g_status[8] = 'e'; g_status[9] = 'd'; g_status[10] = '\0';
}

int rfb_connected(void)
{
    return g_connected;
}

static int read_raw_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                         uint32_t timeout_ms)
{
    if (w == 0u || h == 0u) return 0;
    if ((uint32_t)x + w > RFB_WIDTH || (uint32_t)y + h > RFB_HEIGHT) {
        return fail("RFB rect outside framebuffer");
    }
    for (uint16_t py = 0u; py < h; ++py) {
        uint32_t bytes = (uint32_t)w * 4u;
        if (recv_exact(g_row, bytes, timeout_ms) != 0) {
            return fail("RFB raw data read failed");
        }
        uint32_t *dst = g_fb + (uint32_t)(y + py) * RFB_WIDTH + x;
        for (uint16_t px = 0u; px < w; ++px) {
            uint8_t b = g_row[px * 4u + 0u];
            uint8_t g = g_row[px * 4u + 1u];
            uint8_t r = g_row[px * 4u + 2u];
            dst[px] = ((uint32_t)r << 16u) | ((uint32_t)g << 8u) | (uint32_t)b;
        }
    }
    return 0;
}

static int read_copy_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h)
{
    uint8_t src[4];
    uint16_t sx, sy;
    if (recv_exact(src, sizeof(src), RFB_TIMEOUT) != 0) {
        return fail("RFB CopyRect read failed");
    }
    sx = rd16(src);
    sy = rd16(src + 2);
    if ((uint32_t)sx + w > RFB_WIDTH || (uint32_t)sy + h > RFB_HEIGHT ||
        (uint32_t)x + w > RFB_WIDTH || (uint32_t)y + h > RFB_HEIGHT) {
        return fail("RFB CopyRect outside framebuffer");
    }
    for (uint16_t py = 0u; py < h; ++py) {
        uint32_t *dst = g_fb + (uint32_t)(y + py) * RFB_WIDTH + x;
        const uint32_t *s = g_fb + (uint32_t)(sy + py) * RFB_WIDTH + sx;
        for (uint16_t px = 0u; px < w; ++px) {
            dst[px] = s[px];
        }
    }
    return 0;
}

static int read_update(uint32_t timeout_ms)
{
    uint8_t head[3];
    uint16_t nrects;

    if (recv_exact(head, sizeof(head), timeout_ms) != 0) {
        return fail("RFB update header read failed");
    }
    nrects = rd16(head + 1);
    for (uint16_t i = 0u; i < nrects; ++i) {
        uint8_t rh[12];
        uint16_t x, y, w, h;
        int32_t enc;
        if (recv_exact(rh, sizeof(rh), timeout_ms) != 0) {
            return fail("RFB rect header read failed");
        }
        x = rd16(rh + 0);
        y = rd16(rh + 2);
        w = rd16(rh + 4);
        h = rd16(rh + 6);
        enc = (int32_t)rd32(rh + 8);
        if (enc == 0) {
            if (read_raw_rect(x, y, w, h, timeout_ms) != 0) return -1;
        } else if (enc == 1) {
            if (read_copy_rect(x, y, w, h) != 0) return -1;
        } else if (enc == -223) {
            /* DesktopSize pseudo-encoding: no payload, keep fixed canvas. */
        } else {
            return fail("RFB: unsupported encoding");
        }
    }
    ++g_update_seq;
    return 0;
}

static int read_server_message(uint32_t timeout_ms)
{
    uint8_t type;
    if (recv_exact(&type, 1u, timeout_ms) != 0) {
        return fail("RFB message read failed");
    }
    if (type == 0u) {
        return read_update(timeout_ms);
    }
    if (type == 1u) {          /* SetColourMapEntries */
        uint8_t h[5];
        uint16_t count;
        if (recv_exact(h, sizeof(h), timeout_ms) != 0) {
            return fail("RFB colour map read failed");
        }
        count = rd16(h + 3);
        for (uint16_t i = 0u; i < count; ++i) {
            uint8_t e[6];
            if (recv_exact(e, sizeof(e), timeout_ms) != 0) {
                return fail("RFB colour map read failed");
            }
        }
        return 0;
    }
    if (type == 2u) {          /* Bell */
        return 0;
    }
    if (type == 3u) {          /* ServerCutText */
        uint8_t h[7];
        uint32_t len;
        if (recv_exact(h, sizeof(h), timeout_ms) != 0) {
            return fail("RFB cut text read failed");
        }
        len = rd32(h + 3);
        while (len != 0u) {
            uint8_t chunk[32];
            uint32_t n = len > sizeof(chunk) ? sizeof(chunk) : len;
            if (recv_exact(chunk, n, timeout_ms) != 0) {
                return fail("RFB cut text read failed");
            }
            len -= n;
        }
        return 0;
    }
    return fail("RFB: unknown server message");
}

int rfb_request_frame(uint32_t timeout_ms)
{
    uint8_t req[10];
    uint32_t before;
    if (!g_connected) return -1;
    req[0] = 3u;          /* FramebufferUpdateRequest */
    req[1] = 0u;          /* full, not incremental */
    wr16(req + 2, 0u);
    wr16(req + 4, 0u);
    wr16(req + 6, g_width);
    wr16(req + 8, g_height);
    if (send_bytes(req, sizeof(req)) != 0) {
        return fail("RFB update request send failed");
    }
    /* Server may emit Bell/CutText before the actual update; loop. */
    before = g_update_seq;
    for (int tries = 0; tries < 8; ++tries) {
        if (read_server_message(timeout_ms) != 0) {
            return -1;
        }
        if (g_error) return -1;
        if (g_update_seq != before) return 0;
    }
    return fail("RFB update retry limit");
}

int rfb_pointer(uint8_t mask, uint16_t x, uint16_t y)
{
    uint8_t p[6];
    if (!g_connected) return -1;
    p[0] = 5u;            /* PointerEvent */
    p[1] = mask;
    wr16(p + 2, x);
    wr16(p + 4, y);
    return send_bytes(p, sizeof(p));
}

int rfb_key(int down, uint32_t keysym)
{
    uint8_t p[8];
    if (!g_connected) return -1;
    p[0] = 4u;            /* KeyEvent */
    p[1] = down ? 1u : 0u;
    p[2] = 0u;
    p[3] = 0u;
    p[4] = (uint8_t)(keysym >> 24u);
    p[5] = (uint8_t)(keysym >> 16u);
    p[6] = (uint8_t)(keysym >> 8u);
    p[7] = (uint8_t)(keysym & 0xFFu);
    return send_bytes(p, sizeof(p));
}

const uint32_t *rfb_framebuffer(void)
{
    return g_fb;
}

const char *rfb_status(void)
{
    return g_status;
}
