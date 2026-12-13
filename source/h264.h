#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* Read just the H.264 headers needed for MVD sizing and resynchronization.
 * NAL input includes the one-byte type header and no Annex B prefix. */
typedef struct {
    const uint8_t *next;
    size_t remaining;
    unsigned zeros, bits, byte;
    bool invalid;
} AvcBits;

static inline unsigned avc_bits(AvcBits *b, unsigned n) {
    unsigned result = 0;
    while (n-- && !b->invalid) {
        if (!b->bits) {
            if (b->remaining && b->zeros == 2 && *b->next == 3) {
                b->next++;
                b->remaining--;
                b->zeros = 0;
            }
            if (!b->remaining) { b->invalid = true; break; }
            b->byte = *b->next++;
            b->remaining--;
            b->zeros = b->byte ? 0 : b->zeros + 1;
            b->bits = 8;
        }
        result = (result << 1) | ((b->byte >> --b->bits) & 1);
    }
    return result;
}

static inline unsigned avc_ue(AvcBits *b) {
    unsigned n = 0;
    while (!avc_bits(b, 1)) {
        if (b->invalid || ++n > 30) { b->invalid = true; return 0; }
    }
    return (1u << n) - 1 + avc_bits(b, n);
}

typedef struct {
    unsigned profile, level, id, refs, order;
    unsigned stride, rows, width, height, left, top;
} AvcPicture;

static inline bool avc_sps(const uint8_t *data, size_t len, AvcPicture *pic) {
    if (len < 5 || (data[0] & 0x9f) != 7) return false;
    AvcBits b = { .next = data + 1, .remaining = len - 1 };
    AvcPicture p = {0};
    p.profile = avc_bits(&b, 8);
    avc_bits(&b, 8);
    p.level = avc_bits(&b, 8);
    p.id = avc_ue(&b);
    if (p.id > 31) return false;
    if (p.profile == 100) {
        /* 8-bit 4:2:0 High profile. Skip optional scaling lists. */
        if (avc_ue(&b) != 1 || avc_ue(&b) || avc_ue(&b)) return false;
        avc_bits(&b, 1);
        if (avc_bits(&b, 1)) {
            for (int i = 0; i < 8; i++) {
                if (!avc_bits(&b, 1)) continue;
                int scale = 8;
                for (int j = 0; scale && j < (i < 6 ? 16 : 64); j++) {
                    unsigned code = avc_ue(&b);
                    if (code > 256) return false;
                    int delta = (code & 1) ? (int)(code+1)/2 : -(int)code/2;
                    scale = (scale + delta + 256) % 256;
                }
            }
        }
    } else if (p.profile != 66 && p.profile != 77) return false;
    if (avc_ue(&b) > 12) return false;  /* log2_max_frame_num_minus4 */
    unsigned order = p.order = avc_ue(&b);
    if (order == 0) {
        if (avc_ue(&b) > 12) return false;
    } else if (order == 1) {
        avc_bits(&b, 1);
        avc_ue(&b);
        avc_ue(&b);
        unsigned count = avc_ue(&b);
        if (count > 255) return false;
        while (count--) avc_ue(&b);
    } else if (order != 2) return false;
    p.refs = avc_ue(&b);
    if (p.refs > 16) return false;
    avc_bits(&b, 1);  /* gaps_in_frame_num_value_allowed_flag */
    unsigned cols = avc_ue(&b) + 1;
    unsigned rows = avc_ue(&b) + 1;
    if (!avc_bits(&b, 1) || cols > 4095 || rows > 4095) return false; /* progressive */
    p.stride = 16 * cols;
    p.rows = 16 * rows;
    avc_bits(&b, 1);  /* direct_8x8_inference_flag */
    unsigned right = 0, bottom = 0;
    if (avc_bits(&b, 1)) {
        p.left = 2 * avc_ue(&b);
        right = 2 * avc_ue(&b);
        p.top = 2 * avc_ue(&b);
        bottom = 2 * avc_ue(&b);
    }
    avc_bits(&b, 1);  /* vui_parameters_present_flag */
    if (b.invalid || p.left >= p.stride || right >= p.stride - p.left ||
        p.top >= p.rows || bottom >= p.rows - p.top) return false;
    p.width = p.stride - p.left - right;
    p.height = p.rows - p.top - bottom;
    *pic = p;
    return true;
}

static inline bool avc_pps(const uint8_t *data, size_t len, unsigned *id, unsigned *sps) {
    if (len < 2 || (data[0] & 0x9f) != 8) return false;
    AvcBits b = { .next = data + 1, .remaining = len - 1 };
    *id = avc_ue(&b);
    *sps = avc_ue(&b);
    return !b.invalid && *id <= 255 && *sps <= 31;
}

static inline bool avc_slice(const uint8_t *data, size_t len, unsigned *first, unsigned *pps) {
    if (len < 2 || (data[0] & 0x80)) return false;
    AvcBits b = { .next = data + 1, .remaining = len - 1 };
    *first = avc_ue(&b);
    if (avc_ue(&b) > 9) return false;
    *pps = avc_ue(&b);
    return !b.invalid && *pps <= 255;
}
