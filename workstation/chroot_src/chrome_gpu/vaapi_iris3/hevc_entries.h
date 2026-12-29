/* SPDX-License-Identifier: Apache-2.0 */
#ifndef MOJITO_HEVC_ENTRIES_H
#define MOJITO_HEVC_ENTRIES_H

#include <va/va.h>
#include <va/va_dec_hevc.h>
#include "bitstream.h"

/* Both lengths refer to the original, escaped NAL. The first includes the
 * two-byte HEVC NAL header and ends at byte_alignment(). */
bool hevc_entries(BitWriter *out, const VAPictureParameterBufferHEVC *pic,
                  const VASliceParameterBufferHEVC *slice, const uint8_t *nal,
                  size_t raw_header, size_t payload, unsigned current_refs);

#endif
