/* SPDX-License-Identifier: Apache-2.0 */
#include "encode_headers.h"

/* Iris3 on SM8750 uses parameter set zero and one temporal layer. Reserve
 * ID 15 for the hardware sets. ue(0) = 1 and ue(15) = 000010000 have
 * exactly one byte difference so CABAC alignment and entry offsets stay
 * unchanged. Only the leading bytes of a slice need processing. */
enum { HW_ID = 15, HEADER_LIMIT = 4096 };

static size_t next_start(const uint8_t *src, size_t len) {
    for (size_t i = 2; i < len; ++i) {
        const uint8_t *p = memchr(src + i, 1, len - i);
        if (!p) break;
        i = (size_t)(p - src);
        if (!p[-1] && !p[-2]) return i >= 3 && !p[-3] ? i - 3 : i - 2;
    }
    return len;
}

static bool is_slice(bool hevc, unsigned type) {
    return hevc ? type <= 31 : type == 1 || type == 5;
}

/* Stop at the first VCL header so a frame-sized payload isn't scanned. */
bool enc_has_slice(bool hevc, const uint8_t *data, size_t len) {
    while (len) {
        const uint8_t *nal = skip_start_code(data, &len);
        if (nal == data || len < (hevc ? 3u : 2u) || (*nal & 0x80)) return false;
        if (is_slice(hevc, hevc ? (*nal >> 1) & 63 : *nal & 31)) return true;
        size_t n = next_start(nal, len);
        data = nal + n;
        len -= n;
    }
    return false;
}

static bool read_nal(const uint8_t **data, size_t *len, bool hevc, bool escaped,
                     const uint8_t **nal, size_t *size, unsigned *type) {
    *nal = skip_start_code(*data, len);
    if (*nal == *data || *len < (hevc ? 3u : 2u)) return false;
    /* An unescaped single RBSP can itself contain 00 00 01. */
    *size = escaped ? next_start(*nal, *len) : *len;
    if (*size < (hevc ? 3u : 2u) || (**nal & 0x80)) return false;
    *type = hevc ? (**nal >> 1) & 63 : **nal & 31;
    *len -= *size;
    *data = *nal + *size;
    return true;
}

/* SPS scaling lists affect coding but not the VUI. Skip them using the
 * correct termination rule for each codec. Only 4:2:0 is exposed. */
static bool skip_avc_matrices(BitReader *r) {
    for (unsigned i = 0; i < 8; ++i) {
        if (!br_bit(r)) continue;
        int next = 8;
        for (unsigned j = 0; next && j < (i < 6 ? 16u : 64u); ++j) {
            int delta = br_se(r);
            if (delta < -128 || delta > 127) return false;
            next = (next + delta + 256) % 256;
        }
    }
    return !r->error;
}

static bool skip_hevc_matrices(BitReader *r) {
    for (unsigned size = 0; size < 4; ++size) {
        for (unsigned i = 0; i < (size == 3 ? 2u : 6u); ++i) {
            if (!br_bit(r)) {
                if (br_ue(r) > i) return false;
                continue;
            }
            if (size > 1) {
                int dc = br_se(r);
                if (dc < -7 || dc > 247) return false;
            }
            for (unsigned j = 0; j < (size ? 64u : 16u); ++j) {
                int delta = br_se(r);
                if (delta < -128 || delta > 127) return false;
            }
        }
    }
    return !r->error;
}

/* In an SPS, prediction always refers to the previous short-term
 * picture set. A delta that adds up to zero is omitted. Keep the
 * negative entries closest-first followed by positive closest-first,
 * since that order determines the number of flags in later sets. */
static bool skip_hevc_rps(BitReader *r) {
    unsigned sets = br_ue(r), count = 0;
    int refs[16];
    if (sets > 64) return false;
    for (unsigned i = 0; i < sets; ++i) {
        if (!i || !br_bit(r)) {
            unsigned neg = br_ue(r), pos = br_ue(r);
            if (neg > 16 || pos > 16 - neg) return false;
            count = neg + pos;
            int poc = 0;
            for (unsigned j = 0; j < count; ++j) {
                unsigned diff = br_ue(r);
                if (diff > 32767) return false;
                if (j == neg) poc = 0;
                poc += (j < neg ? -1 : 1) * ((int)diff + 1);
                refs[j] = poc;
                br_bit(r);
            }
            continue;
        }
        int sign = br_bit(r) ? -1 : 1;
        unsigned diff = br_ue(r);
        if (diff > 32767) return false;
        int delta = sign * ((int)diff + 1);
        unsigned n = 0;
        int next[16];
        for (unsigned j = 0; j <= count; ++j) {
            bool use = br_bit(r) || br_bit(r);
            int poc = delta + (j == count ? 0 : refs[j]);
            if (!use || !poc) continue;
            if (n == 16) return false;
            unsigned k = n++;
            while (k && (poc < 0 ? (next[k-1] > 0 || next[k-1] < poc) : next[k-1] > poc)) {
                next[k] = next[k-1];
                --k;
            }
            next[k] = poc;
        }
        memcpy(refs, next, n * sizeof(*refs));
        count = n;
    }
    return !r->error;
}

/* Only the SPS referenced by the slices determines the decoded picture.
 * The encoder emits its own timing, reference lists and coding constraints.
 * Transfer the common display fields (SAR through chroma location) from
 * the client's packed SPS without replacing those hardware parameters. */
static bool skip_avc_sps(BitReader *r) {
    unsigned profile = br_bits(r, 8);
    br_bits(r, 16);  /* constraints and level */
    if (br_ue(r) > 31) return false;
    if (profile == 100) {
        if (br_ue(r) != 1 || br_ue(r) || br_ue(r)) return false; /* 8-bit 4:2:0 */
        br_bit(r);
        if (br_bit(r) && !skip_avc_matrices(r)) return false;
    } else if (profile != 66 && profile != 77) return false;
    if (br_ue(r) > 12) return false;
    unsigned poc = br_ue(r);
    if (poc == 0) {
        if (br_ue(r) > 12) return false;
    } else if (poc == 1) {
        br_bit(r);
        br_se(r);
        br_se(r);
        unsigned count = br_ue(r);
        if (count > 255) return false;
        for (unsigned i = 0; i < count; ++i) br_se(r);
    } else if (poc != 2) return false;
    br_ue(r); /* maximum reference frames */
    br_bit(r);
    br_ue(r);
    br_ue(r);
    if (!br_bit(r)) br_bit(r);
    br_bit(r);
    if (br_bit(r)) for (int i = 0; i < 4; ++i) br_ue(r);
    return !r->error;
}

static bool skip_hevc_sps(BitReader *r, EncDisplay *display) {
    br_bits(r, 4);
    if (br_bits(r, 3)) return false; /* one temporal layer */
    r->bit_pos = 104; /* remaining nesting bit and profile tier level */
    if (br_ue(r) > 15 || br_ue(r) != 1) return false;
    unsigned w = br_ue(r), h = br_ue(r);
    if (br_bit(r)) {
        unsigned left = br_ue(r), right = br_ue(r);
        unsigned top = br_ue(r), bottom = br_ue(r);
        if (2ull * (left + (uint64_t)right) >= w ||
            2ull * (top + (uint64_t)bottom) >= h) return false;
        if (display && !left && !top && right < 8 && bottom < 8) {
            display->coded_w = w;
            display->coded_h = h;
            display->pad_w = 2 * right;
            display->pad_h = 2 * bottom;
        }
    }
    if (br_ue(r) || br_ue(r)) return false; /* 8-bit */
    unsigned poc = br_ue(r);
    if (poc > 12) return false;
    br_bit(r); /* one ordering tuple, independently of the flag */
    for (int i = 0; i < 9; ++i) br_ue(r); /* ordering and transform geometry */
    if (br_bit(r) && br_bit(r) && !skip_hevc_matrices(r)) return false;
    br_bits(r, 2);
    if (br_bit(r)) {
        br_bits(r, 8);
        br_ue(r);
        br_ue(r);
        br_bit(r);
    }
    if (!skip_hevc_rps(r)) return false;
    if (br_bit(r)) {
        unsigned refs = br_ue(r);
        if (refs > 32) return false;
        for (unsigned i = 0; i < refs; ++i) br_bits(r, (int)poc + 5);
    }
    br_bits(r, 2);
    return !r->error;
}

/* start points at vui_parameters_present_flag; end is just before timing
 * (AVC) or neutral_chroma_indication_flag (HEVC). */
static bool display_span(const uint8_t *rbsp, size_t len, bool hevc,
                         size_t *start, size_t *end, EncDisplay *display) {
    BitReader r;
    br_init(&r, rbsp, len);
    if (!(hevc ? skip_hevc_sps(&r, display) : skip_avc_sps(&r))) return false;
    *start = r.bit_pos;
    if (br_bit(&r)) {
        if (br_bit(&r) && br_bits(&r, 8) == 255) br_bits(&r, 32);
        if (br_bit(&r)) br_bit(&r);
        if (br_bit(&r)) {
            br_bits(&r, 4);
            if (br_bit(&r)) br_bits(&r, 24);
        }
        if (br_bit(&r) && (br_ue(&r) > 5 || br_ue(&r) > 5)) return false;
    }
    *end = r.bit_pos;
    return !r.error && *end < len * 8;
}

static void copy_bits(uint8_t *dst, size_t to, const uint8_t *src, size_t from, size_t bits) {
    for (size_t i = 0; i < bits; ++i) {
        if (src[(from + i) / 8] & (0x80u >> ((from + i) % 8)))
            dst[(to + i) / 8] |= (uint8_t)(0x80u >> ((to + i) % 8));
    }
}

bool enc_read_display(EncDisplay *display, bool hevc, const ByteBuf *seq) {
    const uint8_t *data = seq->data;
    size_t len = seq->len, h = hevc ? 2 : 1;
    while (len) {
        const uint8_t *nal;
        size_t size, start, end;
        unsigned type;
        if (!read_nal(&data, &len, hevc, true, &nal, &size, &type)) return false;
        if (type != (hevc ? 33u : 7u)) continue;
        uint8_t rbsp[HEADER_LIMIT];
        if (size - h > sizeof(rbsp)) return false;
        size_t n = nal_to_rbsp(nal + h, size - h, rbsp, sizeof(rbsp));
        *display = (EncDisplay){0};
        if (!display_span(rbsp, n, hevc, &start, &end, display) || end - start > sizeof(display->data) * 8)
            return false;
        if (end > start + 1) {
            display->bits = end - start;
            copy_bits(display->data, 0, rbsp, start, display->bits);
        }
    }
    return true;
}

static bool set_display(uint8_t *rbsp, size_t *len, bool hevc, const EncDisplay *display) {
    size_t start, end;
    if (!display_span(rbsp, *len, hevc, &start, &end, NULL) || display->bits > sizeof(display->data) * 8)
        return false;
    size_t tail = *len * 8;
    while (tail > end && !(rbsp[(tail - 1) / 8] & (0x80u >> ((tail - 1) % 8)))) --tail;
    if (tail <= end) return false; /* missing RBSP stop bit */
    /* If firmware omitted the VUI, insert all remaining optional flags as
     * zeroes. Otherwise retain its entire suffix, including timing and HRD. */
    size_t suffix = start + display->bits + (end == start + 1 ? (hevc ? 6 : 5) : 0);
    size_t bytes = (suffix + tail - end + 7) / 8;
    if (bytes > HEADER_LIMIT) return false;
    uint8_t out[HEADER_LIMIT] = {0};
    copy_bits(out, 0, rbsp, 0, start);
    copy_bits(out, start, display->data, 0, display->bits);
    copy_bits(out, suffix, rbsp, end, tail - end);
    memcpy(rbsp, out, bytes);
    *len = bytes;
    return true;
}

static bool available_id(BitReader *br) {
    return br_ue(br) != HW_ID && !br->error;
}

/* Applications may supply the whole sequence in one buffer or one NAL
 * per parameter buffer. Reject a colliding ID or an unsupported layer
 * layout rather than produce a stream with two conflicting sets. */
bool enc_append_sequence(ByteBuf *out, bool hevc, const uint8_t *data, size_t len, bool escaped) {
    if (!len || len > HEADER_LIMIT || out->len > 4 * HEADER_LIMIT) return false;
    const size_t h = hevc ? 2 : 1;
    while (len) {
        const uint8_t *nal;
        size_t size;
        unsigned type;
        if (!read_nal(&data, &len, hevc, escaped, &nal, &size, &type)) return false;
        uint8_t rbsp[HEADER_LIMIT];
        size_t n = size - h;
        if (escaped) n = nal_to_rbsp(nal + h, n, rbsp, sizeof(rbsp));
        else memcpy(rbsp, nal + h, n);
        BitReader br;
        br_init(&br, rbsp, n);
        if (hevc && type == 32) {
            if (br_bits(&br, 4) == HW_ID || br.error) return false;
        } else if (type == (hevc ? 33u : 7u)) {
            if (hevc && (br_bits(&br, 4) == HW_ID || br_bits(&br, 3))) return false;
            br.bit_pos = hevc ? 104 : 24;
            if (!available_id(&br)) return false;
        } else if (type == (hevc ? 34u : 8u)) {
            if (!available_id(&br) || !available_id(&br)) return false;
        } else {
            return false;
        }
        bb_put_annexb_nal(out, nal, h, rbsp, n);
        if (out->error) return false;
    }
    return true;
}

/* Replace the single bit of ue(0) by ue(15) in an unescaped prefix. */
static bool rename_id(uint8_t *data, size_t *len, size_t pos) {
    size_t byte = pos / 8;
    uint8_t mask = 0x80u >> (pos % 8);
    if (byte >= *len || !(data[byte] & mask) || *len >= HEADER_LIMIT) return false;
    uint8_t old = data[byte];
    memmove(data + byte + 2, data + byte + 1, *len - byte - 1);
    data[byte] = (old & ~(2u * mask - 1)) | (mask >> 4);
    data[byte + 1] = (old & (mask - 1)) | (uint8_t)(mask << 4);
    ++*len;
    return true;
}

static bool rename_parameter_sets(uint8_t *rbsp, size_t *len, bool hevc, unsigned type) {
    if (hevc && (type == 32 || type == 33)) {
        if (!*len || (rbsp[0] >> 4)) return false;
        rbsp[0] |= HW_ID << 4;
        if (type == 32) return true;
        if (rbsp[0] & 14) return false;
    }
    if (type == (hevc ? 33u : 7u))
        return rename_id(rbsp, len, hevc ? 104 : 24);
    /* Rewrite the second field first so the earlier offset is unchanged. */
    return rename_id(rbsp, len, 1) && rename_id(rbsp, len, 0);
}

static bool rename_slice(uint8_t *rbsp, size_t *len, bool hevc, unsigned type) {
    BitReader br;
    br_init(&br, rbsp, *len);
    if (hevc) {
        br_bit(&br);
        if (type >= 16 && type <= 23) br_bit(&br);
    } else {
        br_ue(&br);
        br_ue(&br);
    }
    return !br.error && rename_id(rbsp, len, br.bit_pos);
}

size_t enc_copy_packet(uint8_t *dst, size_t cap, bool hevc, const uint8_t *data, size_t len,
                       const EncDisplay *display) {
    size_t off = 0;
    const size_t h = hevc ? 2 : 1;
    while (len) {
        const uint8_t *nal, *start = data;
        size_t size;
        unsigned type;
        if (!read_nal(&data, &len, hevc, true, &nal, &size, &type)) return 0;
        bool slice = is_slice(hevc, type);
        bool params = hevc ? type >= 32 && type <= 34 : type == 7 || type == 8;
        if (!slice && !params) {
            size_t bytes = (size_t)(data - start);
            if (bytes > cap - off) return 0;
            memcpy(dst + off, start, bytes);
            off += bytes;
            continue;
        }
        /* Stop after a nonzero byte so emulation prevention never crosses
         * the split. Copy the rest of the compressed payload just once. */
        size_t prefix = size;
        if (slice && prefix > 32) {
            prefix = 32;
            while (prefix < size && nal[prefix - 1] <= 3) ++prefix;
        }
        if (prefix > HEADER_LIMIT) return 0;
        uint8_t rbsp[HEADER_LIMIT];
        size_t n = nal_to_rbsp(nal + h, prefix - h, rbsp, sizeof(rbsp));
        if (type == (hevc ? 33u : 7u) && display && display->bits &&
            !set_display(rbsp, &n, hevc, display)) return 0;
        if (!(slice ? rename_slice(rbsp, &n, hevc, type)
                    : rename_parameter_sets(rbsp, &n, hevc, type))) return 0;
        size_t preamble = (size_t)(nal - start) + h;
        if (preamble > cap - off) return 0;
        memcpy(dst + off, start, preamble);
        off += preamble;
        unsigned zeros = 0;
        for (size_t i = 0; i < n; ++i) {
            if (zeros >= 2 && rbsp[i] <= 3) {
                if (off == cap) return 0;
                dst[off++] = 3;
                zeros = 0;
            }
            if (off == cap) return 0;
            dst[off++] = rbsp[i];
            zeros = rbsp[i] ? 0 : zeros + 1;
        }
        if (size - prefix > cap - off) return 0;
        if (size > prefix) {
            memcpy(dst + off, nal + prefix, size - prefix);
            off += size - prefix;
        }
    }
    return off;
}
