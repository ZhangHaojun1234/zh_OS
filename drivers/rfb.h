/* rfb.h - M52: minimal RFB 3.8 client used by the remote Edge experiment. */

#ifndef ZH_OS_RFB_H
#define ZH_OS_RFB_H

#include <stdint.h>

#define RFB_WIDTH  640
#define RFB_HEIGHT 480

int rfb_connect(const char *host, uint16_t port, uint32_t timeout_ms);
void rfb_close(void);
int rfb_connected(void);
int rfb_request_frame(uint32_t timeout_ms);
int rfb_pointer(uint8_t mask, uint16_t x, uint16_t y);
int rfb_key(int down, uint32_t keysym);
const uint32_t *rfb_framebuffer(void);
const char *rfb_status(void);

#endif /* ZH_OS_RFB_H */
