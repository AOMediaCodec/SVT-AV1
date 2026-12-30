/*
 * Copyright(c) 2019 Netflix, Inc.
 *
 * This source code is subject to the terms of the BSD 2 Clause License and
 * the Alliance for Open Media Patent License 1.0. If the BSD 2 Clause License
 * was not distributed with this source code in the LICENSE file, you can
 * obtain it at https://www.aomedia.org/license/software-license. If the
 * Alliance for Open Media Patent License 1.0 was not distributed with this
 * source code in the PATENTS file, you can obtain it at
 * https://www.aomedia.org/license/patent-license.
 */

/******************************************************************************
 * @file IntraBcUtilTest.cc
 *
 * @brief Unit test of Intra BC utility:
 * - svt_aom_is_dv_valid
 *
 * @author Cidana-Edmond
 *
 ******************************************************************************/

#include <vector>

#include "gtest/gtest.h"
#include "definitions.h"
#include "adaptive_mv_pred.h"
#include "aom_dsp_rtcd.h"
#include "av1me.h"
#include "hash.h"
#include "util.h"

extern "C" void setup_test_env();

namespace {
using std::make_tuple;

typedef std::tuple<Mv,            /**< DV */
                   int,           /**< offset of MI row */
                   int,           /**< offset of MI colum */
                   BlockSize, int /**< the result of dv validation function */
                   >
    DvValidationParam;

static const int kSubPelScale = 8;
static const int kTileMaxMibWidth = 8;
static const DvValidationParam dv_validation_params[] = {
    DvValidationParam({{0, 0}}, 0, 0, BLOCK_128X128, 0),
    DvValidationParam({{0, 0}}, 0, 0, BLOCK_64X64, 0),
    DvValidationParam({{0, 0}}, 0, 0, BLOCK_32X32, 0),
    DvValidationParam({{0, 0}}, 0, 0, BLOCK_16X16, 0),
    DvValidationParam({{0, 0}}, 0, 0, BLOCK_8X8, 0),
    DvValidationParam({{0, 0}}, 0, 0, BLOCK_4X4, 0),
    DvValidationParam(
        {{-MAX_SB_SIZE * kSubPelScale, -MAX_SB_SIZE* kSubPelScale}},
        MAX_SB_SIZE / MI_SIZE, MAX_SB_SIZE / MI_SIZE, BLOCK_16X16, 1),
    DvValidationParam({{-MAX_SB_SIZE * kSubPelScale, 0}}, MAX_SB_SIZE / MI_SIZE,
                      MAX_SB_SIZE / MI_SIZE, BLOCK_16X16, 0),
    DvValidationParam({{0, -MAX_SB_SIZE* kSubPelScale}}, MAX_SB_SIZE / MI_SIZE,
                      MAX_SB_SIZE / MI_SIZE, BLOCK_16X16, 1),
    DvValidationParam({{0, MAX_SB_SIZE* kSubPelScale}}, MAX_SB_SIZE / MI_SIZE,
                      MAX_SB_SIZE / MI_SIZE, BLOCK_16X16, 0),
    DvValidationParam({{MAX_SB_SIZE * kSubPelScale, 0}}, MAX_SB_SIZE / MI_SIZE,
                      MAX_SB_SIZE / MI_SIZE, BLOCK_16X16, 0),
    DvValidationParam({{-32 * kSubPelScale, -32 * kSubPelScale}},
                      MAX_SB_SIZE / MI_SIZE, MAX_SB_SIZE / MI_SIZE, BLOCK_32X32,
                      1),
    DvValidationParam({{-32 * kSubPelScale, -32 * kSubPelScale}}, 32 / MI_SIZE,
                      32 / MI_SIZE, BLOCK_32X32, 0),
    DvValidationParam(
        {{-32 * kSubPelScale, -32 * kSubPelScale - kSubPelScale / 2}},
        MAX_SB_SIZE / MI_SIZE, MAX_SB_SIZE / MI_SIZE, BLOCK_32X32, 0),
    DvValidationParam({{-32 * kSubPelScale, -33 * kSubPelScale}},
                      MAX_SB_SIZE / MI_SIZE, MAX_SB_SIZE / MI_SIZE, BLOCK_32X32,
                      1),
    DvValidationParam(
        {{-32 * kSubPelScale - kSubPelScale / 2, -32 * kSubPelScale}},
        MAX_SB_SIZE / MI_SIZE, MAX_SB_SIZE / MI_SIZE, BLOCK_32X32, 0),
    DvValidationParam({{-33 * kSubPelScale, -32 * kSubPelScale}},
                      MAX_SB_SIZE / MI_SIZE, MAX_SB_SIZE / MI_SIZE, BLOCK_32X32,
                      1),
    DvValidationParam(
        {{-MAX_SB_SIZE * kSubPelScale, -MAX_SB_SIZE* kSubPelScale}},
        MAX_SB_SIZE / MI_SIZE, MAX_SB_SIZE / MI_SIZE, BLOCK_LARGEST, 1),
    DvValidationParam(
        {{-MAX_SB_SIZE * kSubPelScale, -(MAX_SB_SIZE + 1) * kSubPelScale}},
        MAX_SB_SIZE / MI_SIZE, MAX_SB_SIZE / MI_SIZE, BLOCK_LARGEST, 0),
    DvValidationParam(
        {{-(MAX_SB_SIZE + 1) * kSubPelScale, -MAX_SB_SIZE* kSubPelScale}},
        MAX_SB_SIZE / MI_SIZE, MAX_SB_SIZE / MI_SIZE, BLOCK_LARGEST, 0),
    DvValidationParam(
        {{-MAX_SB_SIZE * kSubPelScale, -(MAX_SB_SIZE - 1) * kSubPelScale}},
        MAX_SB_SIZE / MI_SIZE, MAX_SB_SIZE / MI_SIZE, BLOCK_LARGEST, 0),
    DvValidationParam(
        {{-(MAX_SB_SIZE - 1) * kSubPelScale, -MAX_SB_SIZE* kSubPelScale}},
        MAX_SB_SIZE / MI_SIZE, MAX_SB_SIZE / MI_SIZE, BLOCK_LARGEST, 1),
    DvValidationParam({{-(MAX_SB_SIZE - 1) * kSubPelScale,
                        -(MAX_SB_SIZE - 1) * kSubPelScale}},
                      MAX_SB_SIZE / MI_SIZE, MAX_SB_SIZE / MI_SIZE,
                      BLOCK_LARGEST, 0),
    DvValidationParam(
        {{MAX_SB_SIZE * kSubPelScale, -MAX_SB_SIZE* kSubPelScale}},
        MAX_SB_SIZE / MI_SIZE, MAX_SB_SIZE / MI_SIZE, BLOCK_LARGEST, 0),
    DvValidationParam({{(kTileMaxMibWidth - 2) * MAX_SB_SIZE * kSubPelScale,
                        -MAX_SB_SIZE* kSubPelScale}},
                      MAX_SB_SIZE / MI_SIZE, MAX_SB_SIZE / MI_SIZE,
                      BLOCK_LARGEST, 0),
    DvValidationParam(
        {{((kTileMaxMibWidth - 2) * MAX_SB_SIZE + 1) * kSubPelScale,
          -MAX_SB_SIZE* kSubPelScale}},
        MAX_SB_SIZE / MI_SIZE, MAX_SB_SIZE / MI_SIZE, BLOCK_LARGEST, 0),
};

class DvValiationTest : public ::testing::TestWithParam<DvValidationParam> {
  public:
    void is_dv_validate() {
        MacroBlockD xd;
        memset(&xd, 0, sizeof(xd));
        xd.tile.mi_row_start = 8 * MAX_MIB_SIZE;
        xd.tile.mi_row_end = 16 * MAX_MIB_SIZE;
        xd.tile.mi_col_start = 24 * MAX_MIB_SIZE;
        xd.tile.mi_col_end =
            xd.tile.mi_col_start + kTileMaxMibWidth * MAX_MIB_SIZE;

        ASSERT_EQ(TEST_GET_PARAM(4),
                  svt_aom_is_dv_valid(TEST_GET_PARAM(0),
                                      &xd,
                                      xd.tile.mi_row_start + TEST_GET_PARAM(1),
                                      xd.tile.mi_col_start + TEST_GET_PARAM(2),
                                      TEST_GET_PARAM(3),
                                      MAX_MIB_SIZE_LOG2));
    }
};

TEST_P(DvValiationTest, IsDvValidate) {
    is_dv_validate();
}

INSTANTIATE_TEST_SUITE_P(AV1, DvValiationTest,
                         ::testing::ValuesIn(dv_validation_params));

TEST(IntraBcHashTest, SharedCandidatesRespectDirectionLimits) {
    const BlockHash candidates[] = {
        {384, 0, 42}, {0, 64, 42}, {64, 64, 43}, {320, 64, 42}};
    const IntraBcHashMatches matches = {candidates, 4, 42};
    uint8_t pixels[72 * 512] = {};
    MacroBlockD xd = {};
    xd.tile.mi_col_end = 512 / MI_SIZE;
    xd.tile.mi_row_end = 128 / MI_SIZE;
    IntraBcContext x = {};
    x.xd = &xd;
    x.approx_inter_rate = 1;
    x.plane[0].src.buf = pixels + 64 * 512 + 384;
    x.plane[0].src.stride = 512;
    x.xdplane[0].pre[0] = x.plane[0].src;
    AomVarianceFnPtr fn = {};
    fn.vf = svt_aom_variance8x8_c;

    const auto search = [&](MvLimits limits, Mv expected) {
        x.mv_limits = limits;
        int cost = INT_MAX;
        Mv best = {};
        svt_av1_intrabc_hash_search(&matches,
                                    &x,
                                    BLOCK_8X8,
                                    384,
                                    64,
                                    {{0, 0}},
                                    MIN_MIB_SIZE_LOG2,
                                    &fn,
                                    &cost,
                                    &best);
        EXPECT_EQ(expected.x, best.x);
        EXPECT_EQ(expected.y, best.y);
        return cost;
    };
    EXPECT_LT(search({-384, 120, -64, -8}, {{0, -64}}), INT_MAX);
    EXPECT_LT(search({-384, -8, -64, 56}, {{-384, 0}}), INT_MAX);
    EXPECT_EQ(search({-320, -8, -64, 56}, {{0, 0}}), INT_MAX);
}

TEST(IntraBcHashTest, BlockHashesMatchFrameHashes) {
    setup_test_env();
    svt_av1_crc32c_table_init();
    constexpr int stride = MAX_SB_SIZE + 8;
    std::vector<uint8_t> pixels(stride * MAX_SB_SIZE);
    std::vector<uint16_t> pixels16(stride * MAX_SB_SIZE);
    for (int i = 0; i < stride * MAX_SB_SIZE; ++i) {
        pixels[i] = (i * 37 + i / stride) & 255;
        pixels16[i] = (i * 53 + i / stride) & 1023;
    }
    Yv12BufferConfig pic = {};
    pic.y_crop_width = pic.y_crop_height = MAX_SB_SIZE;
    pic.y_stride = stride;
    std::vector<uint32_t> src(MAX_SB_SIZE * MAX_SB_SIZE);
    std::vector<uint32_t> dst(src.size());
    for (bool highbd : {false, true}) {
        pic.flags = highbd ? YV12_FLAG_HIGHBITDEPTH : 0;
        pic.y_buffer =
            highbd ? CONVERT_TO_BYTEPTR(pixels16.data()) : pixels.data();
        svt_av1_generate_block_2x2_hash_value(&pic, src.data());
        for (int size = 4, index = 0; size <= MAX_SB_SIZE; size *= 2, ++index) {
            SCOPED_TRACE(::testing::Message() << size << " highbd=" << highbd);
            svt_av1_generate_block_hash_value(
                &pic, size, src.data(), dst.data());
            uint32_t hash1, hash2;
            ASSERT_TRUE(svt_av1_get_block_hash_value(
                pic.y_buffer, stride, size, &hash1, &hash2, highbd));
            EXPECT_EQ((index << 16) | (dst[0] & 0xffff), hash1);
            EXPECT_EQ(dst[0], hash2);
            src.swap(dst);
        }
    }
}

}  // namespace
