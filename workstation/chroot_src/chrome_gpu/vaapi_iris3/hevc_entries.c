/* SPDX-License-Identifier: Apache-2.0 */
#include "hevc_entries.h"

/* H.265 7.3.6.1. VA supplies the original slice and its decoded fields.
 * Rewriting the reference lists changes the number of header bits. Read
 * the original header forwards to find the tile/WPP entry table. A search
 * from the end can mistake extension or offset bits for another valid table. */
static unsigned index_bits(unsigned count) {
    return count < 2 ? 0 : 32u - __builtin_clz(count - 1);
}

static void skip(BitReader *r, size_t n) {
    if (n > r->size * 8 - r->bit_pos) r->error = true;
    else r->bit_pos += n;
}

static bool references(BitReader *r, const VAPictureParameterBufferHEVC *pic) {
    unsigned poc = pic->log2_max_pic_order_cnt_lsb_minus4 + 4;
    if (poc > 16) return false;
    skip(r, poc);
    unsigned sets = pic->num_short_term_ref_pic_sets;
    if (br_bit(r)) {
        if (!sets || br_bits(r, index_bits(sets)) >= sets) return false;
    } else if (pic->st_rps_bits) {
        /* VA counts only the short_term_ref_pic_set(), excluding the flag. */
        skip(r, pic->st_rps_bits);
    } else {
        /* Clients may omit the bit count for a simple explicit list.
         * An inter-predicted list requires the previous SPS set. */
        if (sets && br_bit(r)) return false;
        unsigned before = br_ue(r), after = br_ue(r);
        if (before > 16 || after > 16 - before) return false;
        for (unsigned i = 0; i < before + after; ++i) {
            br_ue(r);
            br_bit(r);
        }
    }
    if (pic->slice_parsing_fields.bits.long_term_ref_pics_present_flag) {
        unsigned total = pic->num_long_term_ref_pic_sps;
        unsigned from_sps = total ? br_ue(r) : 0;
        unsigned explicit_count = br_ue(r);
        if (from_sps > total || from_sps > 16 || explicit_count > 16 - from_sps)
            return false;
        for (unsigned i = 0; i < from_sps + explicit_count; ++i) {
            if (i < from_sps) skip(r, index_bits(total));
            else skip(r, poc + 1);
            if (br_bit(r)) br_ue(r); /* delta_poc_msb_cycle_lt */
        }
    }
    return !r->error;
}

static void weights(BitReader *r, unsigned refs, bool chroma) {
    /* Both sets of presence flags precede variable-length weights. */
    unsigned luma = br_bits(r, refs);
    unsigned uv = chroma ? br_bits(r, refs) : 0;
    unsigned codes = 2 * __builtin_popcount(luma) + 4 * __builtin_popcount(uv);
    for (unsigned i = 0; i < codes; ++i) br_se(r);
}

static bool prediction(BitReader *r, const VAPictureParameterBufferHEVC *pic,
                       unsigned current_refs, bool b, bool chroma, bool temporal_mvp) {
    unsigned l0 = pic->num_ref_idx_l0_default_active_minus1;
    unsigned l1 = pic->num_ref_idx_l1_default_active_minus1;
    if (br_bit(r)) {
        l0 = br_ue(r);
        if (b) l1 = br_ue(r);
    }
    if (l0 > 14 || (b && l1 > 14) || current_refs > 15) return false;
    if (pic->slice_parsing_fields.bits.lists_modification_present_flag && current_refs > 1) {
        unsigned len = index_bits(current_refs);
        if (br_bit(r)) skip(r, len * (l0 + 1));
        if (b && br_bit(r)) skip(r, len * (l1 + 1));
    }
    if (b) br_bit(r); /* mvd_l1_zero_flag */
    if (pic->slice_parsing_fields.bits.cabac_init_present_flag) br_bit(r);
    if (temporal_mvp) {
        bool from_l0 = !b || br_bit(r);
        if (from_l0 ? l0 : l1) br_ue(r);
    }
    if (b ? pic->pic_fields.bits.weighted_bipred_flag : pic->pic_fields.bits.weighted_pred_flag) {
        br_ue(r);
        if (chroma) br_se(r);
        weights(r, l0 + 1, chroma);
        if (b) weights(r, l1 + 1, chroma);
    }
    return br_ue(r) <= 4 && !r->error; /* five_minus_max_num_merge_cand */
}

static bool slice_fields(BitReader *r, const VAPictureParameterBufferHEVC *pic,
                         const VASliceParameterBufferHEVC *slice, unsigned type,
                         unsigned current_refs, unsigned blocks) {
    bool first = br_bit(r);
    if (type >= 16 && type <= 23) br_bit(r);
    if (br_ue(r) > 63 || first != (slice->slice_segment_address == 0)) return false;
    if (!first) {
        bool dep = pic->slice_parsing_fields.bits.dependent_slice_segments_enabled_flag && br_bit(r);
        if (br_bits(r, index_bits(blocks)) != slice->slice_segment_address ||
            dep != slice->LongSliceFlags.fields.dependent_slice_segment_flag)
            return false;
        if (dep) return !r->error;
    }

    skip(r, pic->num_extra_slice_header_bits);
    unsigned kind = br_ue(r);
    if (kind > 2 || kind != slice->LongSliceFlags.fields.slice_type) return false;
    if (pic->slice_parsing_fields.bits.output_flag_present_flag) br_bit(r);
    bool separate = pic->pic_fields.bits.separate_colour_plane_flag;
    bool chroma = pic->pic_fields.bits.chroma_format_idc && !separate;
    if (separate) skip(r, 2);
    bool mvp = false;
    if (type != 19 && type != 20) {
        if (!references(r, pic)) return false;
        if (pic->slice_parsing_fields.bits.sps_temporal_mvp_enabled_flag) mvp = br_bit(r);
    }
    bool sao = false;
    if (pic->slice_parsing_fields.bits.sample_adaptive_offset_enabled_flag) {
        sao = br_bit(r);
        if (chroma) sao |= br_bit(r);
    }
    if (kind < 2 && !prediction(r, pic, current_refs, kind == 0, chroma, mvp)) return false;
    br_se(r); /* slice_qp_delta */
    if (pic->slice_parsing_fields.bits.pps_slice_chroma_qp_offsets_present_flag) {
        br_se(r);
        br_se(r);
    }
    bool disabled = pic->slice_parsing_fields.bits.pps_disable_deblocking_filter_flag;
    if (pic->slice_parsing_fields.bits.deblocking_filter_override_enabled_flag && br_bit(r)) {
        disabled = br_bit(r);
        if (!disabled) {
            br_se(r);
            br_se(r);
        }
    }
    if (pic->pic_fields.bits.pps_loop_filter_across_slices_enabled_flag && (sao || !disabled))
        br_bit(r);
    return !r->error;
}

bool hevc_entries(BitWriter *out, const VAPictureParameterBufferHEVC *pic,
                  const VASliceParameterBufferHEVC *slice, const uint8_t *nal,
                  size_t raw_header, size_t payload, unsigned current_refs) {
    unsigned log2_ctb = 3u + pic->log2_min_luma_coding_block_size_minus3 +
                        pic->log2_diff_max_min_luma_coding_block_size;
    if (log2_ctb < 4 || log2_ctb > 6 || !payload || raw_header < 3 ||
        raw_header > 512 * 1024 || slice->slice_data_byte_offset < 3)
        return false;
    unsigned ctb = 1u << log2_ctb;
    unsigned w = (pic->pic_width_in_luma_samples + ctb - 1) / ctb;
    unsigned h = (pic->pic_height_in_luma_samples + ctb - 1) / ctb;
    if (!w || !h || slice->slice_segment_address >= w * h) return false;

    uint8_t local[2048];
    size_t length = raw_header - 2;
    uint8_t *header = length <= sizeof(local) ? local : malloc(length);
    if (!header) return false;
    size_t n = nal_to_rbsp(nal + 2, length, header, length);
    BitReader r;
    br_init(&r, header, n);
    bool ok = false;
    if (n + 2 != slice->slice_data_byte_offset ||
        !slice_fields(&r, pic, slice, (nal[0] >> 1) & 63, current_refs, w * h))
        goto done;

    unsigned count = br_ue(&r);
    unsigned columns = pic->pic_fields.bits.tiles_enabled_flag ? pic->num_tile_columns_minus1 + 1u : 1u;
    unsigned rows = pic->pic_fields.bits.entropy_coding_sync_enabled_flag ? h :
                    pic->num_tile_rows_minus1 + 1u;
    if (r.error || columns > w || rows > h || count >= columns * rows ||
        (slice->num_entry_point_offsets && count != slice->num_entry_point_offsets)) goto done;
    unsigned bits = count ? br_ue(&r) : 0;
    if (r.error || bits > 31) goto done;
    ++bits;
    BitReader table = r;
    uint64_t sum = 0;
    for (unsigned i = 0; i < count; ++i) {
        sum += (uint64_t)br_bits(&r, bits) + 1;
        if (r.error || sum >= payload) goto done;
    }
    if (pic->slice_parsing_fields.bits.slice_segment_header_extension_present_flag) {
        unsigned bytes = br_ue(&r);
        if (bytes > 256) goto done;
        skip(&r, 8 * bytes);
    }
    if (r.error || br_bit(&r) != 1) goto done;
    while (r.bit_pos % 8)
        if (br_bit(&r) || r.error) goto done;
    if (r.bit_pos != n * 8) goto done;

    bw_ue(out, count);
    if (count) bw_ue(out, bits - 1);
    for (unsigned i = 0; i < count; ++i) bw_bits(out, bits, br_bits(&table, bits));
    ok = !out->buf.error;
done:
    if (header != local) free(header);
    return ok;
}
