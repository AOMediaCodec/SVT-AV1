/*
* Copyright(c) 2025 Meta Platforms, Inc. and affiliates.
*
* This source code is subject to the terms of the BSD 2 Clause License and
* the Alliance for Open Media Patent License 1.0. If the BSD 2 Clause License
* was not distributed with this source code in the LICENSE file, you can
* obtain it at https://www.aomedia.org/license/software-license. If the Alliance for Open
* Media Patent License 1.0 was not distributed with this source code in the
* PATENTS file, you can obtain it at https://www.aomedia.org/license/patent-license.
*/

#include <string.h>

#include "me_context.h"
#include "pcs.h"
#include "sequence_control_set.h"
#include "entropy_coding.h"

#include "rc_process.h"
#include "enc_mode_config.h"

// Inter frames after a key frame that share rate correction updates across mini-GOP positions and use a raised
// Kalman gain floor.
#define RCF_FAST_CONVERGENCE_FRAMES 30
#define RCF_FAST_CONVERGENCE_MIN_GAIN 0.7
#define RCF_LAYER_RATE_FLAT 0.05
#define RCF_LAYER_RATE_LAYERED 0.2

// The top qindex steps below worst_quality are kept for buffer overflow: inter frames may use them only
// while the buffer is above this share of its maximum.
#define OVERFLOW_QINDEX_HEADROOM 8
#define OVERFLOW_BUFFER_PCT 60

// Binary search evaluation function type
typedef double (*arg_eval_fn)(void* ctx, int arg);

static uint8_t NOINLINE clamp_qindex(SequenceControlSet* scs, int qindex) {
    int qmin = quantizer_to_qindex[scs->static_config.min_qp_allowed];
    int qmax = quantizer_to_qindex[scs->static_config.max_qp_allowed];
    return (uint8_t)CLIP3(qmin, qmax, qindex);
}

static EbReferenceObject* get_ref_obj(PictureControlSet* pcs, RefList ref_list, int idx) {
    return pcs->ref_pic_ptr_array[ref_list][idx]->object_ptr;
}

static int NOINLINE get_min_ref_base_q_idx(PictureControlSet* pcs) {
    assert(pcs->ppcs->ref_list0_count_try > 0);
    int q_idx = pcs->ref_base_q_idx[REF_LIST_0][0]; // LAST
    if (pcs->ppcs->ref_list1_count_try > 0) {
        q_idx = AOMMIN(q_idx, pcs->ref_base_q_idx[REF_LIST_1][0]); // BWD
    }
    return q_idx;
}

// Bin of an 8x8 block statistic x, 4 bins per octave of 1 + x: 4 * floor(log2(1 + x)) plus the two bits below the
// leading one. Values from 65534 up share the last bin, STAT8_BINS - 1.
static int rtc_stat_bin(uint32_t x) {
    const uint32_t v   = AOMMIN(x, 65534) + 1;
    const int      msb = get_msb(v);
    // The top three bits of v are 4 plus the two bits below the leading one
    return 4 * (msb - 1) + (int)((v << (31 - msb)) >> 29);
}

// Value of x at the center of a bin of rtc_stat_bin()
static double rtc_stat_bin_center(int bin) {
    return (1 + ((bin & 3) + 0.5) / 4) * (double)(1u << (bin >> 2)) - 1;
}

// The 8x8 block j of 64x64 block b64 lies inside the picture
static bool rtc_8x8_inside(const PictureParentControlSet* ppcs, uint32_t b64, int j) {
    const B64Geom* geom = &ppcs->b64_geom[b64];
    return geom->org_x + j % 8 * 8 < ppcs->aligned_width && geom->org_y + j / 8 * 8 < ppcs->aligned_height;
}

// Key frame size model, a Gaussian rate model of the 8x8 luma blocks:
// bits = KF_MODEL_SCALE * sum over blocks of (log2(1 + variance / (KF_MODEL_Q2_WEIGHT * q^2)) + KF_MODEL_BLOCK_BITS)
#define KF_MODEL_SCALE 15.25
#define KF_MODEL_Q2_WEIGHT 0.02
#define KF_MODEL_BLOCK_BITS 0.05

static double rtc_key_frame_bits(const PictureParentControlSet* ppcs, double quantizer) {
    const double d    = KF_MODEL_Q2_WEIGHT * quantizer * quantizer;
    double       bits = 0;
    for (int b = 0; b < STAT8_BINS; b++) {
        if (ppcs->var8_hist[b]) {
            bits += ppcs->var8_hist[b] * (log2(1 + rtc_stat_bin_center(b) / d) + KF_MODEL_BLOCK_BITS);
        }
    }
    return KF_MODEL_SCALE * bits;
}

// Key frame histogram of the 8x8 luma variances from picture analysis
static void rtc_var8_hist(PictureParentControlSet* ppcs) {
    memset(ppcs->var8_hist, 0, sizeof(ppcs->var8_hist));
    for (uint32_t i = 0; i < ppcs->b64_total_count; i++) {
        const uint16_t* var = &ppcs->variance[i][ME_TIER_ZERO_PU_8x8_0];
        for (int j = 0; j < 64; j++) {
            if (rtc_8x8_inside(ppcs, i, j)) {
                ppcs->var8_hist[rtc_stat_bin(var[j])]++;
            }
        }
    }
}

// These are unscaled bits. To map into frame size see av1_estimate_frame_size()
static double av1_estimate_bits_at_qindex(PictureControlSet* pcs, int qindex, double rcf, uint64_t me_dist) {
    EbBitDepth bit_depth = pcs->scs->encoder_bit_depth;

    double quantizer = svt_av1_convert_qindex_to_q(qindex, bit_depth);
    if (pcs->ppcs->frm_hdr.frame_type == KEY_FRAME) {
        const FrameSize* frm_size = &pcs->ppcs->av1_cm->frm_size;
        return rcf * rtc_key_frame_bits(pcs->ppcs, quantizer) * 512 / (frm_size->frame_width * frm_size->frame_height);
    }
    RATE_CONTROL* rc         = &pcs->scs->enc_ctx->rc;
    double        ref_q      = svt_av1_convert_qindex_to_q(rc->min_ref_base_q_idx, bit_depth);
    double        ref_scale  = sqrt(ref_q) / quantizer;
    int64_t       complexity = AOMMAX(me_dist, 64 * 64 / 4);

    return rcf * complexity * ref_scale / quantizer;
}

typedef struct {
    PictureControlSet* pcs;
    double             rcf;
    uint64_t           me_dist;
} EvalBitsCtx;

static double eval_block_bits(void* ctx, int qindex) {
    EvalBitsCtx* c = (EvalBitsCtx*)ctx;
    return av1_estimate_bits_at_qindex(c->pcs, qindex, c->rcf, c->me_dist);
}

// Generic binary search: finds arg whose eval(ctx, arg) is closest to target.
// eval() must be monotonically decreasing with arg.
static int find_closest_arg(double target, int min_arg, int max_arg, arg_eval_fn eval, void* ctx) {
    int lo_arg = min_arg;
    int hi_arg = max_arg;
    while (lo_arg < hi_arg) {
        int    mid_arg = (lo_arg + hi_arg) >> 1;
        double mid_val = eval(ctx, mid_arg);
        if (mid_val > target) {
            lo_arg = mid_arg + 1;
        } else {
            hi_arg = mid_arg;
        }
    }
    assert(lo_arg == hi_arg);

    int curr_arg = lo_arg;
    if (curr_arg > min_arg) {
        double prev_val = eval(ctx, lo_arg - 1);
        double curr_val = eval(ctx, lo_arg);
        if (fabs(prev_val - target) < fabs(curr_val - target)) {
            curr_arg = lo_arg - 1;
        }
    }

    return curr_arg;
}

/******************************************************************************
* rtc_compute_cr_deltaq
* Find deltaq which changes the size according to rate_ratio
*******************************************************************************/
static int rtc_compute_cr_deltaq(PictureControlSet* pcs, int qindex, double rcf, uint64_t me_dist, double rate_ratio) {
    CyclicRefresh* cr = &pcs->ppcs->cyclic_refresh;
    RATE_CONTROL*  rc = &pcs->scs->enc_ctx->rc;

    // Get current estimated bits for given qindex, then target
    double base_bits   = av1_estimate_bits_at_qindex(pcs, qindex, rcf, me_dist);
    double target_bits = rate_ratio * base_bits;

    int min_qindex = (rate_ratio < 1.0) ? qindex : rc->best_quality;
    int max_qindex = (rate_ratio < 1.0) ? rc->worst_quality : qindex;

    EvalBitsCtx ctx = {pcs, rcf, me_dist};

    // Find closest qindex to generate this size
    int target_index = find_closest_arg(target_bits, min_qindex, max_qindex, eval_block_bits, &ctx);

    target_index = clamp_qindex(pcs->scs, target_index);
    return AOMMAX(target_index - qindex, -cr->max_qdelta_perc * qindex / 100);
}

static void rtc_cyclic_refresh_compute_cr_qdeltas(PictureControlSet* pcs, int qindex, double rcf) {
    CyclicRefresh* cr   = &pcs->ppcs->cyclic_refresh;
    cr->qindex_delta[0] = 0;
    cr->qindex_delta[1] = 0;
    cr->qindex_delta[2] = 0;
    if (cr->actual_num_seg1_sbs) {
        double qdelta       = AOMMIN(4.0, cr->rate_ratio_qdelta);
        cr->qindex_delta[1] = rtc_compute_cr_deltaq(pcs, qindex, rcf, cr->me_distortion[1], qdelta);
    }
    if (cr->actual_num_seg2_sbs) {
        double qdelta       = AOMMIN(8.0, cr->rate_ratio_qdelta_seg2);
        cr->qindex_delta[2] = rtc_compute_cr_deltaq(pcs, qindex, rcf, cr->me_distortion[2], qdelta);
    }
}

static int av1_estimate_frame_size(PictureControlSet* pcs, int qindex, double rcf, bool calc_sb_qindex) {
    CyclicRefresh* cr = &pcs->ppcs->cyclic_refresh;
    RATE_CONTROL*  rc = &pcs->scs->enc_ctx->rc;

    double estimated_size;
    if (cr->apply_cyclic_refresh) {
        if (calc_sb_qindex) {
            rtc_cyclic_refresh_compute_cr_qdeltas(pcs, qindex, rcf);
        }

        // Weight for non-base segments
        double w1 = (double)cr->actual_num_seg1_sbs / pcs->ppcs->b64_total_count;
        double w2 = (double)cr->actual_num_seg2_sbs / pcs->ppcs->b64_total_count;

        // Take segment weighted average for estimated bits.
        estimated_size = (1.0 - w1 - w2) * av1_estimate_bits_at_qindex(pcs, qindex, rcf, cr->me_distortion[0]) +
            w1 * av1_estimate_bits_at_qindex(pcs, qindex + cr->qindex_delta[1], rcf, cr->me_distortion[1]) +
            w2 * av1_estimate_bits_at_qindex(pcs, qindex + cr->qindex_delta[2], rcf, cr->me_distortion[2]);
    } else {
        estimated_size = av1_estimate_bits_at_qindex(pcs, qindex, rcf, rc->cur_avg_base_me_dist);
    }

    // scale to resolution
    FrameSize* frm_size = &pcs->ppcs->av1_cm->frm_size;
    return (int)AOMMAX(estimated_size * frm_size->frame_width * frm_size->frame_height / 512, 1);
}

typedef struct {
    PictureControlSet* pcs;
    double             rcf;
} EvalFrameSizeCtx;

static double eval_frame_size(void* ctx, int qindex) {
    EvalFrameSizeCtx* c = (EvalFrameSizeCtx*)ctx;
    return av1_estimate_frame_size(c->pcs, qindex, c->rcf, true);
}

static void normalize_factors(double* dst, double* src, int i_start, int i_end) {
    double sum = 0.0;
    for (int k = i_start; k < i_end; k++) {
        sum += src[k] * (1 << AOMMAX(k - i_start - 1, 0));
    }
    double avg_factor = sum / (1 << AOMMAX(i_end - i_start - 1, 0));
    for (int k = i_start; k < i_end; k++) {
        dst[k] = src[k] / avg_factor;
    }
}

static int index2tl(int index, int levels) {
    return index ? levels - get_msb(index ^ (index - 1)) : 0;
}

static int calc_pframe_target_size(PictureParentControlSet* ppcs) {
    SequenceControlSet* scs    = ppcs->scs;
    RATE_CONTROL*       rc     = &scs->enc_ctx->rc;
    RateControlCfg*     rc_cfg = &scs->enc_ctx->rc_cfg;

    if (rc->rc_mini_gop_pos == (rc->mini_qop_size - 1)) {
        double weights[1 + MAX_TEMPORAL_LAYERS] = {0};
        double rcf_tlx[1 + MAX_TEMPORAL_LAYERS] = {0};

        // prepare weighted RCFs - core components of layer weights
        int num_layers = rc->rc_num_layers;
        svt_block_on_mutex(rc->rc_mutex);
        for (int k = 1; k < rc->mini_qop_size + 1; k++) {
            int k_tl = index2tl(k - 1, num_layers - 1);
            rcf_tlx[k_tl + 1] += rc->rcf_values[k] / (1 << AOMMAX(k_tl - 1, 0));
        }
        svt_release_mutex(rc->rc_mutex);

        if (ppcs->hierarchical_levels == 0) {
            for (int k = 1; k < num_layers + 1; k++) {
                weights[k] = rcf_tlx[k];
            }
        } else {
            normalize_factors(rcf_tlx, rcf_tlx, 1, num_layers + 1);

            // Adaptive rcf_last + avg_frame_qindex + avg_zeromv model:
            double rcf_last   = rcf_tlx[1 + num_layers - 1];
            double avg_qindex = rc->avg_frame_qindex[INTER_FRAME];
            double avg_zeromv = rc->avg_frame_low_motion;

            // Base layer weight is derived from encoding properties:
            double w0 = -9.32 * rcf_last + 0.023 * avg_qindex + 0.034 * avg_zeromv + 8.14;

            // Saturating intermediate weights:
            // W_k = 1 + amplitude * (1 - exp(-rate * (W0 - 1)))
            // Generalizes to N layers: k=1 is base, k=num_layers is top (weight=1.0)
            double amplitude = 0.81;
            double rate      = 0.83;

            // adjustment for bidiriectional prediction efficiency
            double scale = (scs->static_config.pred_structure == RANDOM_ACCESS) ? 0.5 : 1.0;

            weights[1] = w0;
            for (int k = 2; k < num_layers + 1; k++) {
                double amp = amplitude * (num_layers - k) / (num_layers - 1);
                double w_k = 1.0 + amp * (1.0 - exp(-rate * (AOMMAX(w0, 1.0) - 1.0)));
                weights[k] = w_k * scale;
            }
        }

        // Enforce w0 >= w1 >= ... >= wN (monotonically non-increasing)
        for (int k = num_layers; k >= 2; k--) {
            weights[k - 1] = AOMMAX(weights[k - 1], weights[k]);
        }

        normalize_factors(rc->target_size_factors, weights, 1, num_layers + 1);
    }

    double frame_target = rc->avg_frame_bandwidth;
    double buffer_diff  = (double)rc->buffer_level - rc->optimal_buffer_level;
    double one_pct_bits = 1.0 + rc->optimal_buffer_level / 100.0;

    // temporal dependency and mode decision modulation
    int virtual_tl = index2tl(rc->rc_mini_gop_pos + 1, rc->rc_num_layers - 1);
    frame_target *= rc->target_size_factors[virtual_tl + 1];

    // buffer adjustment, estimate buffer level after this frame
    buffer_diff += frame_target - rc->avg_frame_bandwidth;
    if (buffer_diff > 0) {
        // Lower the target for this frame.
        double pct = AOMMIN(buffer_diff / one_pct_bits, rc_cfg->over_shoot_pct);
        frame_target *= 1.0 - pct / 200;
    } else if (rc->buffer_level < rc->avg_frame_bandwidth / 4) {
        // Increase the target for this frame, less aggresively
        double pct = AOMMIN(-buffer_diff / one_pct_bits, rc_cfg->under_shoot_pct);
        frame_target *= 1.0 + pct / 400;
    }

    return (int)frame_target;
}

// Select SBs for cyclic refresh by advancing the persisted cycling index (with wrapping).
static void cr_select_sbs(PictureParentControlSet* ppcs) {
    SequenceControlSet* scs     = ppcs->scs;
    EncodeContext*      enc_ctx = scs->enc_ctx;
    CyclicRefresh*      cr      = &ppcs->cyclic_refresh;

    const int sbs_in_frame = scs->sb_total_count;
    const int sb_target    = cr->percent_refresh * sbs_in_frame / 100;

    if (sb_target <= 0) {
        cr->sb_start = 0;
        cr->sb_end   = 0;
        return;
    }

    if ((int)enc_ctx->cr_sb_index >= sbs_in_frame) {
        enc_ctx->cr_sb_index = 0;
    }

    cr->sb_start = (uint32_t)enc_ctx->cr_sb_index;
    int sb_end   = enc_ctx->cr_sb_index + sb_target;
    if (sb_end >= sbs_in_frame) {
        sb_end -= sbs_in_frame;
    }
    cr->sb_end = (uint32_t)sb_end;

    enc_ctx->cr_sb_index = sb_end;
}

static void rtc_cyclic_refresh_init(PictureParentControlSet* ppcs) {
    SequenceControlSet* scs = ppcs->scs;
    RATE_CONTROL*       rc  = &scs->enc_ctx->rc;
    CyclicRefresh*      cr  = &ppcs->cyclic_refresh;

    bool is_inter_base_layer = ppcs->slice_type != I_SLICE && ppcs->temporal_layer_index == 0 && !frame_is_leaf(ppcs);
    // Technically it could be used in VBR too, but difference in goals for between CBR and VBR is unclear.
    // Right now VBR forces enormous buffer, which essentially makes it unbounded to set bitrate,
    // while CBR follows set buffer limitation and follows bitrate closely.
    cr->apply_cyclic_refresh = scs->enc_ctx->rc_cfg.mode == AOM_CBR && is_inter_base_layer;

    if (scs->super_block_size != 64) {
        cr->apply_cyclic_refresh = 0;
    }

    int qp_min_thresh = AOMMAX(16, rc->best_quality + 4);
    int qp_max_thresh = 118 * MAXQ >> 7;

    if (rc->avg_frame_qindex[INTER_FRAME] > qp_max_thresh) {
        cr->apply_cyclic_refresh = 0;
    }

    if (rc->avg_frame_qindex[INTER_FRAME] < qp_min_thresh) {
        cr->apply_cyclic_refresh = 0;
    }

    if (rc->avg_frame_low_motion < 50) {
        cr->apply_cyclic_refresh = 0;
    }

    cr->percent_refresh = 20;

    if (cr->percent_refresh <= 0) {
        cr->apply_cyclic_refresh = 0;
    }

    if (!cr->apply_cyclic_refresh) {
        return;
    }

    // Select SBs for refresh by cycling through the frame
    cr_select_sbs(ppcs);
    if (cr->sb_start == 0 && cr->sb_end == 0) {
        cr->apply_cyclic_refresh = 0;
        return;
    }

    // Quantizer-based multiplicative adjustment
    double avg_q = svt_av1_convert_qindex_to_q(rc->avg_frame_qindex[INTER_FRAME], scs->encoder_bit_depth);

    // these values depend in R-Q model in av1_estimate_bits_at_qindex
    // RTC RC uses quadratic model and hence values are not comparable to
    // regular CBR which uses linear model
    double rate_ratio_qdelta_base  = 2.7;
    double rate_ratio_qdelta_scale = 170.0;
    int    rate_boost_fac          = 18;

    cr->max_qdelta_perc   = 60;
    cr->rate_ratio_qdelta = rate_ratio_qdelta_base + avg_q / rate_ratio_qdelta_scale;
    cr->rate_boost_fac    = rate_boost_fac;
}

static int get_rcf_index(PictureParentControlSet* ppcs) {
    if (ppcs->frm_hdr.frame_type == KEY_FRAME) {
        return 0;
    }
    RATE_CONTROL* rc = &ppcs->scs->enc_ctx->rc;
    return ((rc->rc_mini_gop_pos + 1) % rc->mini_qop_size) + 1;
}

static double rtc_get_rate_correction_factor(PictureParentControlSet* ppcs, int width, int height) {
    RATE_CONTROL* rc = &ppcs->scs->enc_ctx->rc;
    svt_block_on_mutex(rc->rc_mutex);
    double rcf = rc->rcf_values[get_rcf_index(ppcs)];
    svt_release_mutex(rc->rc_mutex);

    // Normalize RCF to account for the size-dependent scaling factor.
    FrameSize* frm_size  = &ppcs->av1_cm->frm_size;
    double     res_scale = (double)(frm_size->frame_width * frm_size->frame_height) / (width * height);

    return rcf * res_scale;
}

static void rtc_set_rate_correction_factor(PictureParentControlSet* ppcs, double rcf, int width, int height) {
    // Normalize RCF to account for the size-dependent scaling factor.
    FrameSize* frm_size  = &ppcs->av1_cm->frm_size;
    double     res_scale = (double)(frm_size->frame_width * frm_size->frame_height) / (width * height);

    rcf = fclamp(rcf, MIN_BPB_FACTOR, MAX_BPB_FACTOR) / res_scale;

    RATE_CONTROL* rc = &ppcs->scs->enc_ctx->rc;
    svt_block_on_mutex(rc->rc_mutex);
    rc->rcf_values[get_rcf_index(ppcs)] = rcf;
    svt_release_mutex(rc->rc_mutex);
}

static uint8_t calculate_qindex(PictureControlSet* pcs, SequenceControlSet* scs) {
    PictureParentControlSet* ppcs   = pcs->ppcs;
    RATE_CONTROL*            rc     = &scs->enc_ctx->rc;
    RateControlCfg*          rc_cfg = &scs->enc_ctx->rc_cfg;

    int min_qindex = rc->best_quality;
    int max_qindex = rc->worst_quality;
    int vbv_budget = (int)(rc->maximum_buffer_size - rc->buffer_level + rc->avg_frame_bandwidth);
    int max_size   = AOMMIN(rc->max_frame_bandwidth, vbv_budget);
    int min_size   = AOMMAX(rc->avg_frame_bandwidth >> 4, FRAME_OVERHEAD_BITS);

    if (frame_is_intra_only(ppcs)) {
        rc->frames_to_key = scs->static_config.intra_period_length + 1;

        ppcs->base_frame_target = (int)(rc->avg_frame_bandwidth * rc->target_size_factors[0]);

        if (rc_cfg->max_intra_bitrate_pct && scs->enc_ctx->rc_cfg.mode == AOM_CBR) {
            int maxi = rc->avg_frame_bandwidth * rc_cfg->max_intra_bitrate_pct / 100;
            max_size = AOMMIN(max_size, maxi);
        }
    } else {
        rc->min_ref_base_q_idx = get_min_ref_base_q_idx(pcs);

        if (pcs->ref_slice_type[REF_LIST_0][0] == I_SLICE) {
            // A key frame is coded far above the steady-state qindex; let the first inter frames recover quickly.
            min_qindex = MAX(min_qindex, rc->min_ref_base_q_idx - 16 * 4);
        } else {
            EbReferenceObject* ref_obj         = get_ref_obj(pcs, REF_LIST_0, 0);
            bool               is_higher_layer = ref_obj->tmp_layer_idx < pcs->temporal_layer_index &&
                (pcs->ppcs->hierarchical_levels != 0);
            int min_limit = is_higher_layer ? 0 : 8;
            int max_limit = is_higher_layer ? 32 : 16;
            min_qindex    = MAX(min_qindex, rc->min_ref_base_q_idx - min_limit * 4);
            max_qindex    = MIN(max_qindex, rc->min_ref_base_q_idx + max_limit * 4);
        }
        if (rc->buffer_level * 100 < rc->maximum_buffer_size * OVERFLOW_BUFFER_PCT) {
            max_qindex = MIN(max_qindex, MAX(min_qindex, rc->worst_quality - OVERFLOW_QINDEX_HEADROOM));
        }
        ppcs->base_frame_target = calc_pframe_target_size(ppcs);

        if (rc_cfg->max_inter_bitrate_pct && scs->enc_ctx->rc_cfg.mode == AOM_CBR) {
            int maxp = rc->avg_frame_bandwidth * rc_cfg->max_inter_bitrate_pct / 100;
            max_size = AOMMIN(max_size, maxp);
        }
    }
    ppcs->base_frame_target = AOMMAX(AOMMIN(ppcs->base_frame_target, max_size), min_size);
    ppcs->this_frame_target = ppcs->base_frame_target;

    rtc_cyclic_refresh_init(ppcs);
    svt_aom_cyclic_refresh_setup(ppcs);

    int    width  = ppcs->av1_cm->frm_size.frame_width;
    int    height = ppcs->av1_cm->frm_size.frame_height;
    double rcf    = rtc_get_rate_correction_factor(ppcs, width, height);

    EvalFrameSizeCtx ctx = {pcs, rcf};

    int qindex = find_closest_arg(ppcs->this_frame_target, min_qindex, max_qindex, eval_frame_size, &ctx);
    return clamp_qindex(scs, qindex);
}

bool svt_av1_rc_try_reserve_frame_skip(SequenceControlSet* scs, bool protected_input) {
    const uint8_t max_skips = scs->static_config.max_allowed_consecutive_frames_skips;
    if (max_skips == 0) {
        return false;
    }

    RATE_CONTROL* rc = &scs->enc_ctx->rc;
    svt_block_on_mutex(rc->rc_mutex);

    bool skip = false;
    if (protected_input || rc->consecutive_frame_skips >= max_skips) {
        rc->consecutive_frame_skips = 0;
    } else if (rc->frame_skip_credits > 0) {
        rc->frame_skip_credits--;
        rc->frame_skip_reservations++;
        rc->consecutive_frame_skips++;
        skip = true;
    } else {
        rc->consecutive_frame_skips = 0;
    }

    svt_release_mutex(rc->rc_mutex);
    return skip;
}

void svt_av1_rc_publish_frame_skip_credits(const SequenceControlSet* scs, RATE_CONTROL* rc) {
    const uint8_t max_skips = scs->static_config.max_allowed_consecutive_frames_skips;

    svt_block_on_mutex(rc->rc_mutex);
    if (max_skips == 0 || rc->frame_skip_reservations > 0 || rc->avg_frame_bandwidth <= 0 ||
        rc->buffer_level < rc->maximum_buffer_size) {
        svt_release_mutex(rc->rc_mutex);
        return;
    }

    const int64_t required = (rc->buffer_level - rc->maximum_buffer_size) / rc->avg_frame_bandwidth + 1;
    const uint8_t credits  = (uint8_t)AOMMIN(required, max_skips);
    rc->frame_skip_credits = AOMMAX(rc->frame_skip_credits, credits);
    svt_release_mutex(rc->rc_mutex);
}

void svt_av1_rc_apply_frame_skip_drain(RATE_CONTROL* rc, int64_t* drain_bits, uint32_t* drain_count) {
    const int64_t  bits  = *drain_bits;
    const uint32_t count = *drain_count;
    *drain_bits          = 0;
    *drain_count         = 0;

    if (bits <= 0 && count == 0) {
        return;
    }

    svt_block_on_mutex(rc->rc_mutex);
    rc->buffer_level = AOMMAX(0, rc->buffer_level - bits);
    assert(rc->frame_skip_reservations >= count);
    rc->frame_skip_reservations = rc->frame_skip_reservations >= count ? rc->frame_skip_reservations - count : 0;
    svt_release_mutex(rc->rc_mutex);
}

// 0.7 fits 640x360; smaller frames need a proportionally smaller factor (linear in frame dimension).
static double rtc_initial_inter_rcf(PictureControlSet* pcs) {
    FrameSize* frm_size = &pcs->ppcs->av1_cm->frm_size;
    double     scale    = sqrt((double)frm_size->frame_width * frm_size->frame_height / (360.0 * 640.0));
    return fclamp(0.7 * scale, 0.2, 0.7);
}

// Key frame repair. A key frame held to its cap can leave detailed content far coarser than the bitrate sustains. While
// the picture moves, the inter frames after it are then coded at a qindex too high to bring the detail back, and spend
// their bits without repairing it. Instead, the frames after such a key frame refine it band by band: each spends its
// target on as many superblocks as that codes at KF_REPAIR_QINDEX and leaves the rest at the worst quality, where motion
// compensation carries what is already refined. A second pass takes what moved past the band in the first.
#define KF_REPAIR_QINDEX 100 // much above, residuals over a coarse reference mostly quantize to zero
// Seconds of the bitrate the picture costs at that qindex: below, inter frames afford it by themselves; above, the repair
// takes too long
#define KF_REPAIR_MIN_SECONDS 0.25
#define KF_REPAIR_MAX_SECONDS 0.45
#define KF_REPAIR_MIN_QINDEX_GAIN 40 // the key frame is coarser than the repair by more than this
#define KF_REPAIR_EXTRA_PASSES 1
#define KF_REPAIR_SB_BITS_RATE 0.3
#define KF_REPAIR_MAX_B64_SAD (64 * 64) // motion search SAD of an unchanged 64x64 block

// Decide after a key frame whether the frames that follow repair it
static void kf_repair_start(PictureParentControlSet* ppcs) {
    SequenceControlSet* scs = ppcs->scs;
    RATE_CONTROL*       rc  = &scs->enc_ctx->rc;

    rc->kf_repair_left = 0;
    if (scs->enc_ctx->rc_cfg.mode != AOM_CBR || scs->super_block_size != 64 || ppcs->hierarchical_levels > 0 ||
        rc->best_quality > KF_REPAIR_QINDEX ||
        ppcs->frm_hdr.quantization_params.base_q_idx <= KF_REPAIR_QINDEX + KF_REPAIR_MIN_QINDEX_GAIN) {
        return;
    }
    const double second = (double)rc->avg_frame_bandwidth * ppcs->frame_rate_numerator / ppcs->frame_rate_denominator;
    const double bits = rtc_key_frame_bits(ppcs, svt_av1_convert_qindex_to_q(KF_REPAIR_QINDEX, scs->encoder_bit_depth));
    if (bits < KF_REPAIR_MIN_SECONDS * second || bits > KF_REPAIR_MAX_SECONDS * second) {
        return;
    }
    rc->kf_repair_left    = ppcs->b64_total_count;
    rc->kf_repair_passes  = KF_REPAIR_EXTRA_PASSES;
    rc->kf_repair_pos     = 0;
    rc->kf_repair_sb_bits = AOMMAX(bits / ppcs->b64_total_count, 1.0);
}

// Most of the picture moves and is otherwise unchanged, as a scrolled page is, so that motion compensation keeps what is
// refined. Content that changes as it moves would lose it, and what holds still is left to the cyclic refresh.
static bool kf_repair_motion(const PictureParentControlSet* ppcs) {
    const uint32_t total = ppcs->b64_total_count;
    uint32_t       still = 0, unchanged = 0;
    for (uint32_t i = 0; i < total; i++) {
        const Mv mv = ppcs->pa_me_data->me_results[i]->me_mv_array[0];
        still += ABS(mv.x) <= 1 && ABS(mv.y) <= 1;
        unchanged += ppcs->me_8x8_distortion[i] < KF_REPAIR_MAX_B64_SAD;
    }
    return still * 2 < total && unchanged * 4 > total * 3;
}

// The qindex of an inter frame that repairs, with its band set, or qindex itself
static int kf_repair_frame(PictureParentControlSet* ppcs, int qindex) {
    RATE_CONTROL* rc = &ppcs->scs->enc_ctx->rc;

    ppcs->kf_repair = (KfRepair){0};
    if (rc->kf_repair_left <= 0 || ppcs->slice_type == I_SLICE || ppcs->hierarchical_levels > 0 ||
        !kf_repair_motion(ppcs)) {
        return qindex;
    }
    if (qindex <= KF_REPAIR_QINDEX || rc->kf_repair_pos >= ppcs->b64_total_count) {
        // The whole frame affords it, or the frame size changed
        rc->kf_repair_left = 0;
        return qindex;
    }
    ppcs->kf_repair.start = rc->kf_repair_pos;
    ppcs->kf_repair.count = (int)CLIP3(1, rc->kf_repair_left, ppcs->this_frame_target / rc->kf_repair_sb_bits);
    ppcs->cyclic_refresh.apply_cyclic_refresh = 0;
    return KF_REPAIR_QINDEX;
}

void svt_av1_rc_kf_repair_sb_qindex(PictureControlSet* pcs) {
    const PictureParentControlSet* ppcs  = pcs->ppcs;
    FrameHeader*                   hdr   = &pcs->ppcs->frm_hdr;
    const int                      total = pcs->sb_total_count;
    const int                      worst = ppcs->scs->enc_ctx->rc.worst_quality;

    hdr->delta_q_params.delta_q_present = 1;
    for (int i = 0; i < total; i++) {
        const int from_start         = (i - ppcs->kf_repair.start + total) % total;
        pcs->sb_ptr_array[i]->qindex = (uint8_t)(from_start < ppcs->kf_repair.count
                                                     ? hdr->quantization_params.base_q_idx
                                                     : worst);
    }
}

void svt_av1_rc_calc_qindex_rtc_cbr(PictureControlSet* pcs) {
    PictureParentControlSet* ppcs = pcs->ppcs;
    SequenceControlSet*      scs  = ppcs->scs;

    if (frame_is_intra_only(ppcs)) {
        rtc_var8_hist(ppcs);
    }

    bool full_update = pcs->picture_number == 0 || ppcs->seq_param_changed;
    bool soft_update = ppcs->bitrate_changed || ppcs->frame_rate_changed;
    if (full_update || soft_update) {
        RATE_CONTROL*   rc     = &scs->enc_ctx->rc;
        RateControlCfg* rc_cfg = &scs->enc_ctx->rc_cfg;

        // Use per-PCS runtime rate values for thread-safe access; these are
        // actual run time values which could be adjusted mid encoding via
        // RATE_CHANGE_EVENT / FRAME_RATE_CHANGE_EVENT.
        int32_t bandwidth = ppcs->target_bit_rate;
        int64_t starting  = rc_cfg->starting_buffer_level_ms;
        int64_t optimal   = rc_cfg->optimal_buffer_level_ms;
        int64_t maximum   = rc_cfg->maximum_buffer_size_ms;

        // API uses inverse leaky bucket definition with maximum size and
        // other RC modes model it such that buffer level could go negative,
        // which is rather confusing.
        // Convert parameters to classic leaky bucket where input rate is
        // rate of data generated by encoder and output rate is network rate.
        // a) keep starting same as original CBR for easier comparison
        rc->starting_buffer_level = starting * bandwidth / 1000;
        // b) invert optimal buffer level
        rc->optimal_buffer_level = (maximum - optimal) * bandwidth / 1000;
        // c) maximum is irrelevant now, as buffer is clipped as max(0, buf)
        rc->maximum_buffer_size = maximum * bandwidth / 1000;

        if (full_update) {
            // First frame: full initialization
            svt_av1_rc_init(scs);
            for (int k = 0; k < MAX_TEMPORAL_LAYERS; k++) {
                rc->size_unit_log_bits_valid[k] = false;
            }

            // d) invert current buffer level
            rc->buffer_level = (maximum - starting) * bandwidth / 1000;

            // flat uses virtual 3-layer RC model for adaptive bit distribution
            rc->rc_num_layers =
                pcs->ppcs->hierarchical_levels == 0 ? 3 /*3-layer*/ : pcs->ppcs->hierarchical_levels + 1;
            rc->rc_mini_gop_pos = 0;
            int num_layers      = rc->rc_num_layers;
            for (int k = 0; k < num_layers + 1; k++) {
                rc->target_size_factors[k] = 1.0; // flat at start
            }
            rc->mini_qop_size = 1 << (num_layers - 1);
            double inter_rcf  = rtc_initial_inter_rcf(pcs);
            for (int k = 0; k < rc->mini_qop_size + 1; k++) {
                rc->rcf_values[k] = k == 0 ? 1.0 : inter_rcf;
            }
            for (int k = 0; k < 2; k++) {
                rc->rcf_kalman_P[k] = 1.0; // high initial uncertainty for fast convergence
                rc->rcf_kalman_R[k] = 0.08;
            }
            rc->rcf_layer_rate = pcs->ppcs->hierarchical_levels == 0 ? RCF_LAYER_RATE_FLAT : RCF_LAYER_RATE_LAYERED;
            if (scs->enc_ctx->rc_cfg.mode == AOM_CBR) {
                // just to match existent CBR
                rc->target_size_factors[0] = rc->starting_buffer_level / (2.0 * rc->avg_frame_bandwidth);
            } else {
                // TODO: VBR
                rc->target_size_factors[0] = 10;
            }
        } else {
            // Bitrate change: incremental update preserving learned RC state
            // Recompute frame bandwidth from runtime rate values
            double framerate = (double)ppcs->frame_rate_numerator / (double)ppcs->frame_rate_denominator;
            if (framerate < 0.1) {
                framerate = 30.0;
            }
            rc->avg_frame_bandwidth = (int)(bandwidth / framerate);
            rc->max_frame_bandwidth = AOMMAX(rc->avg_frame_bandwidth, rc->max_frame_bandwidth);
        }
    }

    RATE_CONTROL* rc = &scs->enc_ctx->rc;
    svt_av1_rc_apply_frame_skip_drain(rc, &ppcs->frame_skip_drain_bits, &ppcs->frame_skip_count);

    // Dynamic resolution resize (parity with libaom RT, which runs the resize decision in
    // its realtime RC path): the dedicated RTC-CBR controller must run the same decision as
    // the generic low-delay path, otherwise --rtc + --resize-mode DYNAMIC is a silent no-op.
    if (scs->static_config.resize_mode == RESIZE_DYNAMIC && scs->static_config.pass == ENC_SINGLE_PASS &&
        scs->static_config.pred_structure == LOW_DELAY) {
        svt_aom_dynamic_resize_decision(ppcs);
    }

    int qindex = kf_repair_frame(ppcs, calculate_qindex(pcs, scs));

    if (ppcs->cyclic_refresh.apply_cyclic_refresh) {
        // compute CR qdeltas with final qindex
        int width  = ppcs->av1_cm->frm_size.frame_width;
        int height = ppcs->av1_cm->frm_size.frame_height;

        double rcf = rtc_get_rate_correction_factor(ppcs, width, height);
        rtc_cyclic_refresh_compute_cr_qdeltas(pcs, qindex, rcf);
    }

    ppcs->frm_hdr.quantization_params.base_q_idx = qindex;
}

// An inter frame moves the factors of all inter positions by its Kalman step, so they learn from every inter frame, and
// the positions of its own virtual temporal layer by an extra rcf_layer_rate step, which tracks the bias between layers.
static void rtc_update_inter_rate_correction_factors(PictureParentControlSet* ppcs, double innovation, double gain) {
    RATE_CONTROL* rc    = &ppcs->scs->enc_ctx->rc;
    const int     layer = index2tl(get_rcf_index(ppcs) - 1, rc->rc_num_layers - 1);
    svt_block_on_mutex(rc->rc_mutex);
    for (int k = 1; k < rc->mini_qop_size + 1; k++) {
        const bool   same_layer = index2tl(k - 1, rc->rc_num_layers - 1) == layer;
        const double step       = (gain + (same_layer ? rc->rcf_layer_rate : 0.0)) * innovation;
        rc->rcf_values[k]       = fclamp(rc->rcf_values[k] * exp(step), MIN_BPB_FACTOR, MAX_BPB_FACTOR);
    }
    svt_release_mutex(rc->rc_mutex);
}

static void rtc_update_rate_correction_factors(PictureParentControlSet* ppcs) {
    int    width      = ppcs->av1_cm->frm_size.frame_width;
    int    height     = ppcs->av1_cm->frm_size.frame_height;
    int    base_q_idx = ppcs->frm_hdr.quantization_params.base_q_idx;
    double rcf        = rtc_get_rate_correction_factor(ppcs, width, height);

    // Do not update the rate factors for arf overlay frames.
    if (ppcs->is_overlay) {
        return;
    }

    RATE_CONTROL* rc = &ppcs->scs->enc_ctx->rc;
    if (ppcs->frm_hdr.frame_type != KEY_FRAME) {
        // Do not update the rate factors for repeated pictures
        if (rc->cur_avg_base_me_dist == 0) {
            return;
        }
    }

    // Work out how big we would have expected the frame to be at this Q given
    // the current correction factor.
    int estimated_size = av1_estimate_frame_size(ppcs->child_pcs, base_q_idx, rcf, false);
    if (ppcs->sb_rc.raised) {
        estimated_size = (int)AOMMAX(estimated_size * ppcs->sb_rc.size_ratio, 1);
    }

    // Work out a size correction factor.
    double correction_factor = 1.0 * ppcs->projected_frame_size / estimated_size;

    // Clamp correction factor to prevent anything too extreme
    correction_factor = AOMMAX(correction_factor, 0.25);
    correction_factor = AOMMIN(correction_factor, 4.0);

    // Kalman filter update for RCF.
    // State: log(rcf). Observation: log(rcf * correction_factor) = log(rcf) + log(cf).
    // Innovation is log(correction_factor) — how much the model was off.
    //
    // Process noise Q: how much log(rcf) can change per frame (content variation).
    // Measurement noise R: adaptive, estimated from observed innovation variance.
    static const double Q     = 0.04;
    static const double R_MIN = 0.04; // floor to prevent over-reaction

    const bool key_frame = ppcs->frm_hdr.frame_type == KEY_FRAME;
    const int  k         = key_frame ? 0 : 1;

    // Innovation in log domain
    double innovation = log(correction_factor);

    // Adaptive R: track EMA of squared innovations as measurement noise estimate
    rc->rcf_kalman_R[k] += 0.05 * (innovation * innovation - rc->rcf_kalman_R[k]);
    double R = AOMMAX(R_MIN, rc->rcf_kalman_R[k]);

    // Predict step: P increases by process noise
    double P = rc->rcf_kalman_P[k] + Q;
    // Update step: Kalman gain
    double K = P / (P + R);
    if (!key_frame && rc->frames_since_key < RCF_FAST_CONVERGENCE_FRAMES) {
        K = AOMMAX(K, RCF_FAST_CONVERGENCE_MIN_GAIN);
    }
    // Update estimation variance
    rc->rcf_kalman_P[k] = (1.0 - K) * P;

    // Update state: log(rcf) += K * innovation
    if (key_frame) {
        rtc_set_rate_correction_factor(ppcs, rcf * exp(K * innovation), width, height);
    } else {
        rtc_update_inter_rate_correction_factors(ppcs, innovation, K);
    }
}

// Inter frame-size predictor: coded bits ~ size units (coefficient counts from EncDec) times the bits per size unit,
// an exponential average per temporal layer
#define SIZE_UNIT_CALIBRATION_RATE 0.2

// Bits per size unit before the first inter frame of the layer is coded
#define SIZE_UNIT_DEFAULT_BITS 1.0

static double rtc_inter_size_unit_bits(const PictureParentControlSet* ppcs) {
    const RATE_CONTROL* rc = &ppcs->scs->enc_ctx->rc;
    const int           tl = ppcs->temporal_layer_index;
    return rc->size_unit_log_bits_valid[tl] ? exp(rc->size_unit_log_bits[tl]) : SIZE_UNIT_DEFAULT_BITS;
}

// A frame with this many times the mean size units of its layer (a cut after static content) can cost several times
// the bits per size unit the predictor was calibrated on
#define SIZE_UNIT_JUMP_RATIO 4.0

static bool rtc_size_unit_jump(const PictureParentControlSet* ppcs) {
    const RATE_CONTROL* rc = &ppcs->scs->enc_ctx->rc;
    const int           tl = ppcs->temporal_layer_index;
    return rc->size_unit_log_bits_valid[tl] && ppcs->size_units > SIZE_UNIT_JUMP_RATIO * rc->size_unit_mean[tl];
}

static void rtc_update_size_unit_bits(PictureParentControlSet* ppcs) {
    if (frame_is_intra_only(ppcs) || ppcs->projected_frame_size <= 0) {
        return;
    }
    RATE_CONTROL* rc  = &ppcs->scs->enc_ctx->rc;
    const int     tl  = ppcs->temporal_layer_index;
    const double  obs = log(ppcs->projected_frame_size / (ppcs->size_units + 1.0));
    if (rc->size_unit_log_bits_valid[tl]) {
        rc->size_unit_log_bits[tl] += SIZE_UNIT_CALIBRATION_RATE * (obs - rc->size_unit_log_bits[tl]);
        rc->size_unit_mean[tl] += SIZE_UNIT_CALIBRATION_RATE * ((double)ppcs->size_units - rc->size_unit_mean[tl]);
    } else {
        rc->size_unit_log_bits[tl]       = obs;
        rc->size_unit_log_bits_valid[tl] = true;
        rc->size_unit_mean[tl]           = (double)ppcs->size_units;
    }
}

// Update the buffer level: leaky bucket model.
// In contrast to other RC modes bucket here is infinite in size - no data is dropped at
// encoder itself. Higher level simply means delayed transmission over constant rate network.
// However bucket cannot go below empty (negative) - unused bits are simply lost.
static void rtc_update_buffer_level(PictureParentControlSet* ppcs, int encoded_frame_size) {
    RATE_CONTROL* rc = &ppcs->scs->enc_ctx->rc;

    // Non-viewable frames are a special case and are treated as pure overhead.
    rc->buffer_level += encoded_frame_size;
    if (ppcs->frm_hdr.showable_frame) {
        rc->buffer_level -= rc->avg_frame_bandwidth;
    }

    // Clip the buffer level.
    rc->buffer_level = AOMMAX(0, rc->buffer_level);
}

// Post-encode VBV recode decision for RTC CBR.
// After EncDec finishes, evaluates whether the frame would overflow the VBV buffer.
bool svt_av1_rc_recode_decision_rtc_cbr(PictureControlSet* pcs) {
    PictureParentControlSet* ppcs   = pcs->ppcs;
    RATE_CONTROL*            rc     = &ppcs->scs->enc_ctx->rc;
    RateControlCfg*          rc_cfg = &ppcs->scs->enc_ctx->rc_cfg;

    // Prevent re-entry: only one recode pass
    if (ppcs->loop_count > 0) {
        return false;
    }

    // A key frame repair sizes its own frames
    if (ppcs->kf_repair.count) {
        return false;
    }

    // Can't reduce frame size if already on worst quality
    if (ppcs->frm_hdr.quantization_params.base_q_idx >= rc->worst_quality) {
        return false;
    }

    int projected_frame_size = (int)ROUND_POWER_OF_TWO(ppcs->pcs_total_rate, AV1_PROB_COST_SHIFT);
    projected_frame_size += (ppcs->frm_hdr.frame_type == KEY_FRAME) ? 13 : 0;
    if (!frame_is_intra_only(ppcs)) {
        // The mode-decision rate of inter frames is far off and depends on thread timing: only a size-unit jump uses it
        const int predicted  = (int)(rtc_inter_size_unit_bits(ppcs) * (ppcs->size_units + 1));
        projected_frame_size = rtc_size_unit_jump(ppcs) ? AOMMAX(predicted, projected_frame_size) : predicted;
    }

    // The superblock-level control keeps its frames within the cap
    int64_t max_frame_size = INT64_MAX;
    int     max_pct        = frame_is_intra_only(ppcs) ? rc_cfg->max_intra_bitrate_pct : rc_cfg->max_inter_bitrate_pct;
    if (rc_cfg->mode == AOM_CBR && max_pct > 0 && !ppcs->sb_rc.active) {
        max_frame_size = (int64_t)rc->avg_frame_bandwidth * max_pct / 100;
    }

    // Project VBV buffer after this frame
    int64_t projected_buffer = rc->buffer_level + projected_frame_size - rc->avg_frame_bandwidth;
    if (projected_buffer <= rc->maximum_buffer_size && projected_frame_size <= max_frame_size) {
        return false;
    }

    int new_q_idx = rc->worst_quality;

    // Frame would overflow the VBV and/or the frame cap. Compute target size that fits.
    int target_size = (int)AOMMIN(max_frame_size, rc->maximum_buffer_size - rc->buffer_level + rc->avg_frame_bandwidth);
    if (target_size >= FRAME_OVERHEAD_BITS) {
        // Use R-Q model to find the qindex that produces target_size
        int    width  = ppcs->av1_cm->frm_size.frame_width;
        int    height = ppcs->av1_cm->frm_size.frame_height;
        double rcf    = rtc_get_rate_correction_factor(ppcs, width, height);

        // Correct RCF based on actual vs estimated size ratio
        // so the recode QP accounts for the model error
        int    base_q_idx     = ppcs->frm_hdr.quantization_params.base_q_idx;
        double estimated_size = av1_estimate_frame_size(pcs, base_q_idx, rcf, false);
        if (ppcs->sb_rc.raised) {
            estimated_size *= ppcs->sb_rc.size_ratio;
        }
        double correction = (double)projected_frame_size / estimated_size;
        rcf *= correction;

        EvalFrameSizeCtx ctx = {pcs, rcf};
        new_q_idx = find_closest_arg(target_size, rc->best_quality, rc->worst_quality, eval_frame_size, &ctx);

        // New QP must be strictly higher than original, otherwise recode is pointless
        new_q_idx = AOMMAX(base_q_idx + 4, new_q_idx);
        new_q_idx = clamp_qindex(ppcs->scs, new_q_idx);
    }

    // Store new qindex for recode
    ppcs->frm_hdr.quantization_params.base_q_idx = new_q_idx;
    // recode_loop_decision_maker() then clears delta_q_present and codes the re-encode at base_q_idx
    ppcs->sb_rc = (SbRcFrame){0};

    return true;
}

// Frame skips drain a sustained overload, a link that cannot carry even the worst-quality frames: the buffer has been
// above its maximum for more than a second's worth of frames since it was last below the optimal level. A shorter
// overload, e.g. after a key frame or a target drop, drains through the qindex. For 10 s after a sustained overload,
// any overload skips at once: the link has just shown that it cannot carry the stream.
static bool rtc_frame_skips_allowed(PictureParentControlSet* ppcs) {
    RATE_CONTROL* rc        = &ppcs->scs->enc_ctx->rc;
    const double  framerate = (double)ppcs->frame_rate_numerator / (double)ppcs->frame_rate_denominator;
    const int     fps       = framerate < 0.1 ? 30 : (int)(framerate + 0.5);
    if (rc->buffer_level >= rc->maximum_buffer_size) {
        rc->overload_frames++;
    } else if (rc->buffer_level < rc->optimal_buffer_level) {
        rc->overload_frames = 0;
    }
    const bool recent_sustained_overload = rc->sustained_overload_memory > 0;
    if (recent_sustained_overload) {
        rc->sustained_overload_memory--;
    }
    if (rc->overload_frames > fps) {
        if (rc->buffer_level >= rc->maximum_buffer_size) {
            rc->sustained_overload_memory = 10 * fps;
        }
        return true;
    }
    return recent_sustained_overload;
}

static void kf_repair_update(PictureParentControlSet* ppcs) {
    RATE_CONTROL* rc    = &ppcs->scs->enc_ctx->rc;
    const int     count = ppcs->kf_repair.count;
    const int     size  = ppcs->projected_frame_size;
    const int     total = ppcs->b64_total_count;

    rc->kf_repair_sb_bits += KF_REPAIR_SB_BITS_RATE * (AOMMAX((double)size / count, 200.0) - rc->kf_repair_sb_bits);
    rc->kf_repair_pos = (rc->kf_repair_pos + count) % total;
    rc->kf_repair_left -= count;
    if (rc->kf_repair_left <= 0 && rc->kf_repair_passes > 0) {
        rc->kf_repair_left = total;
        rc->kf_repair_passes--;
    }
    // The rate correction factors learn what the whole frame costs at this qindex, for the frames after the repair
    ppcs->projected_frame_size = (int)AOMMIN((double)size * total / count, (double)INT32_MAX);
    rtc_update_rate_correction_factors(ppcs);
    ppcs->projected_frame_size = size;
}

void svt_av1_rc_postencode_update_rtc_cbr(PictureParentControlSet* ppcs) {
    RATE_CONTROL* rc      = &ppcs->scs->enc_ctx->rc;
    FrameHeader*  frm_hdr = &ppcs->frm_hdr;

    // Update rate control heuristics
    ppcs->projected_frame_size = (int)ppcs->total_num_bits;
    rtc_update_size_unit_bits(ppcs);

    // Post encode loop adjustment of Q prediction.
    if (ppcs->kf_repair.count) {
        kf_repair_update(ppcs);
    } else {
        rtc_update_rate_correction_factors(ppcs);
    }
    if (frm_hdr->frame_type == KEY_FRAME) {
        kf_repair_start(ppcs);
    }

    rtc_update_buffer_level(ppcs, ppcs->projected_frame_size);
    if (rtc_frame_skips_allowed(ppcs)) {
        svt_av1_rc_publish_frame_skip_credits(ppcs->scs, rc);
    }

    int qindex = svt_av1_rc_sb_rc_frame_qindex(ppcs);

    if (frm_hdr->frame_type == KEY_FRAME) {
        rc->avg_frame_qindex[KEY_FRAME] = ROUND_POWER_OF_TWO(3 * rc->avg_frame_qindex[KEY_FRAME] + qindex, 2);

        rc->frames_since_key        = 0;
        rc->frames_since_cdf_update = 0;
        rc->rc_mini_gop_pos         = 0;
    } else if (!ppcs->is_overlay) {
        rc->avg_frame_qindex[INTER_FRAME] = ROUND_POWER_OF_TWO(3 * rc->avg_frame_qindex[INTER_FRAME] + qindex, 2);
        // Maintain last_q for the dynamic-resize decision (its only consumer); the RTC path
        // otherwise leaves it stale. Store the raw qindex: the resize UP test compares against
        // worst_quality and svt_av1_resize_reset_rc against a regulated qindex, both qindex-domain.
        // Gated so the default (resize-off) RTC path is bit-identical.
        if (ppcs->scs->static_config.resize_mode == RESIZE_DYNAMIC) {
            rc->last_q[INTER_FRAME] = qindex;
        }

        int avg_cnt_zeromv = (int)ppcs->child_pcs->avg_cnt_zeromv;
        if (rc->avg_frame_low_motion == 0) {
            rc->avg_frame_low_motion = avg_cnt_zeromv;
        } else {
            rc->avg_frame_low_motion = ROUND_POWER_OF_TWO(3 * rc->avg_frame_low_motion + avg_cnt_zeromv, 2);
        }
        rc->rc_mini_gop_pos = (rc->rc_mini_gop_pos + 1) % rc->mini_qop_size;
    }
}

// Superblock-level frame-size control (sb_rate_control): before each superblock, the frame size is projected from the
// coded superblocks and the expected shares of the rest; above the cap or the VBV room, the superblock is coded at a
// higher qindex. Decisions read only superblocks that the EncDec segment dependencies guarantee are coded.
#define SB_RC_DELTA_Q_RES 4
#define SB_RC_MAX_INTER_RAISE 48 // intra frames may go up to the worst quality
#define SB_RC_INTER_PRIOR 0.25 // weight of the rate control estimate in inter projections (share of the frame)
#define SB_RC_MIN_CODED_SHARE 0.1 // coded share of the frame before projecting
#define SB_RC_MIN_SHARE 0.1 // floor of a superblock share, relative to the mean
#define SB_RC_MIN_REMAINING_FRACTION 0.05 // floor of the bits left for the rest, relative to their projection

static double sb_rc_q(const PictureParentControlSet* ppcs, int qindex) {
    return svt_av1_convert_qindex_to_q(qindex, ppcs->scs->encoder_bit_depth);
}

// Rate model bits ~ q^-e, e = 1 (intra) or 2 (inter): x^e and x^(-1/e)
static double sb_rc_pow(const PictureParentControlSet* ppcs, double x) {
    return frame_is_intra_only(ppcs) ? x : x * x;
}

static double sb_rc_inv_root(const PictureParentControlSet* ppcs, double x) {
    return 1 / (frame_is_intra_only(ppcs) ? x : sqrt(x));
}

// Raise step: a multiple of delta_q_res keeps the superblock qindex representable
static int sb_rc_q_step(const PictureParentControlSet* ppcs) {
    return AOMMAX(SB_RC_DELTA_Q_RES, ppcs->frm_hdr.delta_q_params.delta_q_res);
}

static SbRcSuperblock* sb_rc_row(const PictureControlSet* pcs, const TileGroupInfo* tgi, uint32_t y) {
    const PictureParentControlSet* ppcs = pcs->ppcs;
    const uint32_t pic_width_in_sb      = (ppcs->aligned_width + ppcs->scs->sb_size - 1) / ppcs->scs->sb_size;
    return &pcs->sb_rc_sb[(y + tgi->tile_group_sb_start_y) * pic_width_in_sb + tgi->tile_group_sb_start_x];
}

// Bits of an 8x8 block ~ log2(1 + e / (w * q^2)) + c, e = source variance (intra) or squared mean ME residual (inter)
#define SB_RC_INTER_Q2_WEIGHT 0.02
#define SB_RC_MODEL_SCALE 1024

// Bits per 8x8 block of each statistic bin at qindex, times SB_RC_MODEL_SCALE
static const uint16_t* sb_rc_model_bits(const PictureParentControlSet* ppcs, bool intra, int qindex) {
    RATE_CONTROL* rc   = &ppcs->scs->enc_ctx->rc;
    uint16_t*     bits = rc->sb_rc_model_bits[intra][qindex];
    if (!rc->sb_rc_model_valid[intra][qindex]) {
        const double q2 = sb_rc_q(ppcs, qindex) * sb_rc_q(ppcs, qindex);
        for (int b = 0; b < STAT8_BINS; b++) {
            const double x = rtc_stat_bin_center(b);
            const double v = intra ? log2(1 + x / (KF_MODEL_Q2_WEIGHT * q2)) + KF_MODEL_BLOCK_BITS
                                   : log2(1 + (x / 64) * (x / 64) / (SB_RC_INTER_Q2_WEIGHT * q2));
            bits[b]        = (uint16_t)(v * SB_RC_MODEL_SCALE + 0.5);
        }
        rc->sb_rc_model_valid[intra][qindex] = true;
    }
    return bits;
}

// Model bits of 64x64 block i at qindex; intra 8x8 blocks outside the picture take bin 0
static double sb_rc_b64_bits(const PictureParentControlSet* ppcs, bool intra, uint32_t i, int qindex) {
    const uint16_t* model = sb_rc_model_bits(ppcs, intra, qindex);
    const uint16_t* stat  = intra ? &ppcs->variance[i][ME_TIER_ZERO_PU_8x8_0] : &ppcs->me_8x8_block_dist[i * 64];
    uint32_t        units = 0;
    for (int j = 0; j < 64; j++) {
        units += model[intra && !rtc_8x8_inside(ppcs, i, j) ? 0 : rtc_stat_bin(stat[j])];
    }
    return (double)units / SB_RC_MODEL_SCALE;
}

// Expected share of the frame size per superblock (equal for superblocks other than 64x64)
static void sb_rc_set_shares(PictureControlSet* pcs) {
    PictureParentControlSet* ppcs  = pcs->ppcs;
    SbRcSuperblock*          sb    = pcs->sb_rc_sb;
    const uint32_t           n     = pcs->sb_total_count;
    const bool               intra = frame_is_intra_only(ppcs);
    const bool               b64   = ppcs->scs->sb_size == 64 && ppcs->b64_total_count == n;
    double                   sum   = 0;
    for (uint32_t i = 0; i < n; i++) {
        const double v = b64 ? sb_rc_b64_bits(ppcs, intra, i, sb[i].plan_qindex) : 1.0;
        sb[i].share    = (float)v;
        sum += v;
    }
    const double floor_share = sum > 0 ? SB_RC_MIN_SHARE * sum / n : 1.0;
    double       total       = 0;
    for (uint32_t i = 0; i < n; i++) {
        sb[i].share = (float)AOMMAX(sb[i].share, floor_share);
        total += sb[i].share;
    }
    for (uint32_t i = 0; i < n; i++) {
        sb[i].share = (float)(sb[i].share / total);
    }
}

void svt_av1_rc_sb_rc_setup(PictureControlSet* pcs) {
    PictureParentControlSet* ppcs    = pcs->ppcs;
    RATE_CONTROL*            rc      = &ppcs->scs->enc_ctx->rc;
    RateControlCfg*          rc_cfg  = &ppcs->scs->enc_ctx->rc_cfg;
    FrameHeader*             frm_hdr = &ppcs->frm_hdr;
    SbRcFrame*               state   = &ppcs->sb_rc;
    const bool               intra   = frame_is_intra_only(ppcs);
    const uint32_t           max_pct = intra ? rc_cfg->max_intra_bitrate_pct : rc_cfg->max_inter_bitrate_pct;
    const int                base_q  = frm_hdr->quantization_params.base_q_idx;
    // VBV room: buffer_level is the backlog
    const double limit = AOMMIN((double)rc->avg_frame_bandwidth * max_pct / 100,
                                (double)(rc->maximum_buffer_size - rc->buffer_level + rc->avg_frame_bandwidth));
    // Cyclic refresh is the only user of delta q the control combines with
    const bool cr_delta_q = frm_hdr->delta_q_params.delta_q_present && ppcs->cyclic_refresh.apply_cyclic_refresh;

    *state = (SbRcFrame){0};
    if (!ppcs->scs->static_config.sb_rate_control || limit <= 0 ||
        (frm_hdr->delta_q_params.delta_q_present && !cr_delta_q) || base_q == 0 || base_q >= rc->worst_quality) {
        return;
    }
    SbRcSuperblock* sb = pcs->sb_rc_sb;
    for (uint32_t i = 0; i < pcs->sb_total_count; i++) {
        sb[i] = (SbRcSuperblock){.plan_qindex = cr_delta_q ? pcs->sb_ptr_array[i]->qindex : (uint8_t)base_q};
    }
    sb_rc_set_shares(pcs);
    for (uint32_t tg = 0; tg < (uint32_t)ppcs->tile_group_cols * ppcs->tile_group_rows; tg++) {
        const TileGroupInfo* tgi = &ppcs->tile_group_info[tg];
        for (uint32_t y = 0; y < tgi->tile_group_height_in_sb; y++) {
            SbRcSuperblock* row = sb_rc_row(pcs, tgi, y);
            double          sum = 0;
            for (uint32_t x = 0; x < tgi->tile_group_width_in_sb; x++) {
                sum += row[x].share;
                row[x].row.share = sum;
            }
        }
    }
    state->max_q = (uint8_t)(intra ? rc->worst_quality : AOMMIN(rc->worst_quality, base_q + SB_RC_MAX_INTER_RAISE));
    state->limit = limit;
    if (!intra) {
        const FrameSize* frm_size = &ppcs->av1_cm->frm_size;
        const double     rcf      = rtc_get_rate_correction_factor(ppcs, frm_size->frame_width, frm_size->frame_height);
        state->est                = av1_estimate_frame_size(pcs, base_q, rcf, false);
        state->unit_bits          = rtc_inter_size_unit_bits(ppcs);
    }
    if (!cr_delta_q) {
        frm_hdr->delta_q_params.delta_q_present = 1;
        frm_hdr->delta_q_params.delta_q_res     = SB_RC_DELTA_Q_RES;
        state->delta_q                          = true;
    }
    state->active = true;
}

// BAND_INDEX(x, y) < b iff x + y < sb_rc_band_end(b); ROW_INDEX(y) < r iff y < sb_rc_row_end(r)
static int32_t sb_rc_band_end(const EncDecSegments* seg, uint32_t b) {
    return (int32_t)((b * seg->sb_band_count + seg->segment_band_count - 1) / seg->segment_band_count);
}

static int32_t sb_rc_row_end(const EncDecSegments* seg, uint32_t r) {
    return (int32_t)((r * seg->sb_row_count + seg->segment_row_count - 1) / seg->segment_row_count);
}

// Sums over the superblocks coded before the segment: a prefix of each superblock row
void svt_av1_rc_sb_rc_start_segment(PictureControlSet* pcs, uint16_t tile_group_idx, uint32_t segment_row,
                                    uint32_t segment_band, SbRcSegment* segment) {
    *segment = (SbRcSegment){0};
    if (!pcs->ppcs->sb_rc.active) {
        return;
    }
    const EncDecSegments* seg           = pcs->enc_dec_segment_ctrl[tile_group_idx];
    const TileGroupInfo*  tgi           = &pcs->ppcs->tile_group_info[tile_group_idx];
    const int32_t         width         = tgi->tile_group_width_in_sb;
    const int32_t         band_end      = sb_rc_band_end(seg, segment_band + 1);
    const int32_t         prev_band_end = sb_rc_band_end(seg, segment_band);
    const uint32_t        row_begin     = (uint32_t)sb_rc_row_end(seg, segment_row);
    const uint32_t        row_end       = (uint32_t)sb_rc_row_end(seg, segment_row + 1);
    for (uint32_t y = 0; y < tgi->tile_group_height_in_sb; y++) {
        const SbRcSuperblock* row = sb_rc_row(pcs, tgi, y);
        segment->tg_share += row[width - 1].row.share;
        const int32_t n = y < row_end ? CLIP3(0, width, (y < row_begin ? band_end : prev_band_end) - (int32_t)y) : 0;
        if (n > 0) {
            segment->coded.bits += row[n - 1].row.bits;
            segment->coded.plan_bits += row[n - 1].row.plan_bits;
            segment->coded.share += row[n - 1].row.share;
        }
    }
}

void svt_av1_rc_sb_rc_start_sb(PictureControlSet* pcs, const SbRcSegment* segment, uint16_t sb_index) {
    const PictureParentControlSet* ppcs  = pcs->ppcs;
    const SbRcFrame*               state = &ppcs->sb_rc;
    if (!state->active) {
        return;
    }
    const SbRcSums* coded    = &segment->coded;
    const double    tg_share = segment->tg_share;
    const int       base     = ppcs->frm_hdr.quantization_params.base_q_idx;
    const int       q_step   = sb_rc_q_step(ppcs);

    int raise = 0;
    if (tg_share > 0 && coded->share >= SB_RC_MIN_CODED_SHARE * tg_share) {
        // Bits per share at the planned qindex, shrunk toward the rate control estimate
        const double prior   = (frame_is_intra_only(ppcs) ? 0 : SB_RC_INTER_PRIOR) * tg_share;
        const double density = (coded->plan_bits + prior * state->est) / (coded->share + prior);
        const double remain  = (tg_share - coded->share) * density;
        const double limit   = state->limit * tg_share;
        if (remain > 0 && coded->bits + remain > limit) {
            const double fraction = AOMMAX(limit - coded->bits, SB_RC_MIN_REMAINING_FRACTION * remain) / remain;
            const double q_target = sb_rc_q(ppcs, base) * sb_rc_inv_root(ppcs, fraction);
            while (base + raise + q_step <= state->max_q && sb_rc_q(ppcs, base + raise) < q_target) {
                raise += q_step;
            }
        }
    }
    const int plan = pcs->sb_rc_sb[sb_index].plan_qindex;
    while (raise > 0 && plan + raise > state->max_q) {
        raise -= q_step;
    }
    pcs->sb_ptr_array[sb_index]->qindex = (uint8_t)(plan + raise);
}

void svt_av1_rc_sb_rc_end_sb(PictureControlSet* pcs, SbRcSegment* segment, uint32_t x_sb, uint16_t sb_index,
                             uint64_t size_units, uint64_t md_rate) {
    const PictureParentControlSet* ppcs  = pcs->ppcs;
    const SbRcFrame*               state = &ppcs->sb_rc;
    if (!state->active) {
        return;
    }
    SbRcSuperblock* sb   = &pcs->sb_rc_sb[sb_index];
    const double    bits = frame_is_intra_only(ppcs) ? (double)md_rate / (1 << AV1_PROB_COST_SHIFT)
                                                     : size_units * state->unit_bits;
    const int       q    = pcs->sb_ptr_array[sb_index]->qindex;
    sb->plan_bits        = (float)(q == sb->plan_qindex
                                       ? bits
                                       : bits * sb_rc_pow(ppcs, sb_rc_q(ppcs, q) / sb_rc_q(ppcs, sb->plan_qindex)));
    segment->coded.bits += (float)bits;
    segment->coded.plan_bits += sb->plan_bits;
    segment->coded.share += sb->share;
    // Row prefix sums for the segments that start later
    const SbRcSums left = x_sb > 0 ? pcs->sb_rc_sb[sb_index - 1].row : (SbRcSums){0};
    sb->row.bits        = left.bits + (float)bits;
    sb->row.plan_bits   = left.plan_bits + sb->plan_bits;
}

void svt_av1_rc_sb_rc_finish(PictureControlSet* pcs) {
    PictureParentControlSet* ppcs  = pcs->ppcs;
    SbRcFrame*               state = &ppcs->sb_rc;
    if (!state->active) {
        return;
    }
    const SbRcSuperblock* sb    = pcs->sb_rc_sb;
    const int             base  = ppcs->frm_hdr.quantization_params.base_q_idx;
    double                total = 0;
    for (uint32_t i = 0; i < pcs->sb_total_count; i++) {
        total += sb[i].plan_bits;
        state->raised |= pcs->sb_ptr_array[i]->qindex > sb[i].plan_qindex;
    }
    if (!state->raised) {
        // Code the frame exactly as without the control
        if (state->delta_q) {
            ppcs->frm_hdr.delta_q_params.delta_q_present = 0;
        }
        return;
    }
    // Size of the coded qindex mix relative to the plan, and the uniform qindex of the same size
    double ratio = 0;
    for (uint32_t i = 0; i < pcs->sb_total_count; i++) {
        const double share = total > 0 ? sb[i].plan_bits / total : sb[i].share;
        ratio += share *
            sb_rc_pow(ppcs, sb_rc_q(ppcs, sb[i].plan_qindex) / sb_rc_q(ppcs, pcs->sb_ptr_array[i]->qindex));
    }
    const double q_target = sb_rc_q(ppcs, base) * sb_rc_inv_root(ppcs, ratio);
    int          qeff     = base;
    for (int q = base + 1; q <= state->max_q; q++) {
        if (fabs(sb_rc_q(ppcs, q) - q_target) < fabs(sb_rc_q(ppcs, qeff) - q_target)) {
            qeff = q;
        }
    }
    state->size_ratio = ratio;
    state->qeff       = (uint8_t)qeff;
}

uint8_t svt_av1_rc_sb_rc_frame_qindex(const PictureParentControlSet* ppcs) {
    return ppcs->sb_rc.raised ? ppcs->sb_rc.qeff : ppcs->frm_hdr.quantization_params.base_q_idx;
}
