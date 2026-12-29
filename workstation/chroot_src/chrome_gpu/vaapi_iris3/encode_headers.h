/* SPDX-License-Identifier: Apache-2.0 */
#ifndef MOJITO_ENCODE_HEADERS_H
#define MOJITO_ENCODE_HEADERS_H

#include "bitstream.h"

/* Keep application parameter sets separate from the firmware's actual
 * coding tools. Muxers may store the application sets out of band and
 * restore them immediately before an IDR, after the firmware headers. */
bool enc_append_sequence(ByteBuf *out, bool hevc, const uint8_t *data, size_t len, bool escaped);

/* The 8-bit 4:2:0 display fields common to AVC and HEVC fit in 85 bits. */
typedef struct {
    uint8_t data[12];
    unsigned bits;
    /* HEVC packed SPS geometry. VA's sequence struct lacks a conformance
     * window. Only right/bottom alignment padding is removed by Iris. */
    unsigned coded_w, coded_h, pad_w, pad_h;
} EncDisplay;

bool enc_read_display(EncDisplay *display, bool hevc, const ByteBuf *seq);

/* A capture may contain parameter sets only, even when longer than a slice. */
bool enc_has_slice(bool hevc, const uint8_t *data, size_t len);

/* Return bytes written or zero on invalid or unsupported firmware output. */
size_t enc_copy_packet(uint8_t *dst, size_t cap, bool hevc, const uint8_t *data, size_t len,
                       const EncDisplay *display);

#endif
