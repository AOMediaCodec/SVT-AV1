/*
 * Copyright(c) 2026 Alliance for Open Media. All rights reserved
 *
 * This source code is subject to the terms of the BSD 3 Clause Clear License
 * and the Alliance for Open Media Patent License 1.0. If the BSD 3 Clause Clear
 * License was not distributed with this source code in the LICENSE file, you
 * can obtain it at https://www.aomedia.org/license/software-license. If the
 * Alliance for Open Media Patent License 1.0 was not distributed with this
 * source code in the PATENTS file, you can obtain it at
 * https://www.aomedia.org/license/patent-license.
 */

/******************************************************************************
 * @file SbNeighborsReadyTest.cc
 *
 * @brief Unit test for svt_aom_sb_neighbors_ready(): with several tile groups,
 * which are coded concurrently, mode decision may use the left and top
 * superblocks only inside the superblock's own tile.
 ******************************************************************************/

#include "gtest/gtest.h"
#include "block_structures.h"

namespace {

TileInfo make_tile(int32_t mi_col_start, int32_t mi_row_start) {
    TileInfo tile = {};
    tile.mi_col_start = mi_col_start;
    tile.mi_row_start = mi_row_start;
    tile.mi_col_end = mi_col_start + 64;
    tile.mi_row_end = mi_row_start + 64;
    return tile;
}

// Low delay codes one tile group per tile.
const uint32_t kTileGroups = 4;

TEST(SbNeighborsReady, FirstRowAndColumnOfATileHaveNoNeighbors) {
    const TileInfo tile = make_tile(0, 0);
    EXPECT_FALSE(svt_aom_sb_neighbors_ready(0, 0, &tile, kTileGroups));
    EXPECT_FALSE(svt_aom_sb_neighbors_ready(64, 0, &tile, kTileGroups));
    EXPECT_FALSE(svt_aom_sb_neighbors_ready(0, 64, &tile, kTileGroups));
    EXPECT_TRUE(svt_aom_sb_neighbors_ready(64, 64, &tile, kTileGroups));
}

TEST(SbNeighborsReady, TileEdgesInsideThePicture) {
    // A tile that starts at pixel column 128 (mi 32) and pixel row 64 (mi 16).
    const TileInfo tile = make_tile(32, 16);
    // The tile origin
    EXPECT_FALSE(svt_aom_sb_neighbors_ready(128, 64, &tile, kTileGroups));
    // The left neighbour is in the previous tile column
    EXPECT_FALSE(svt_aom_sb_neighbors_ready(128, 128, &tile, kTileGroups));
    // The top neighbour is in the previous tile row
    EXPECT_FALSE(svt_aom_sb_neighbors_ready(192, 64, &tile, kTileGroups));
    EXPECT_TRUE(svt_aom_sb_neighbors_ready(192, 128, &tile, kTileGroups));
}

TEST(SbNeighborsReady, PositionsAreComparedInMiUnits) {
    // 32x32 steps around a tile that starts at pixel 64, 64 (mi 16, 16)
    const TileInfo tile = make_tile(16, 16);
    EXPECT_FALSE(svt_aom_sb_neighbors_ready(64, 96, &tile, kTileGroups));
    EXPECT_FALSE(svt_aom_sb_neighbors_ready(96, 64, &tile, kTileGroups));
    EXPECT_TRUE(svt_aom_sb_neighbors_ready(96, 96, &tile, kTileGroups));
}

TEST(SbNeighborsReady, OneTileGroupUsesNeighborsAcrossTileEdges) {
    // One tile group codes all its tiles in one wavefront, which codes the left
    // and top superblocks first.
    const TileInfo tile = make_tile(32, 16);
    EXPECT_TRUE(svt_aom_sb_neighbors_ready(128, 64, &tile, 1));
    EXPECT_TRUE(svt_aom_sb_neighbors_ready(128, 128, &tile, 1));
    EXPECT_TRUE(svt_aom_sb_neighbors_ready(192, 64, &tile, 1));
}

}  // namespace
