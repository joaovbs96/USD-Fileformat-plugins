/*
Copyright 2023 Adobe. All rights reserved.
This file is licensed to you under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License. You may obtain a copy
of the License at http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software distributed under
the License is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR REPRESENTATIONS
OF ANY KIND, either express or implied. See the License for the specific language
governing permissions and limitations under the License.
*/
#include <common_gtest_args.h>
#include <common_gtest_fs.h>
#include <fileformatutils/images.h>
#include <fileformatutils/layerRead.h>
#include <fileformatutils/test.h>
#include <gtest/gtest.h>
#include <pxr/usd/ar/asset.h>
#include <pxr/usd/ar/resolver.h>
#include <pxr/usd/sdf/assetPath.h>
#include <pxr/usd/usd/attribute.h>
#include <pxr/usd/usd/prim.h>
#include <pxr/usd/usd/primRange.h>
#include <pxr/usd/usd/stage.h>

#include <algorithm>
#include <set>

PXR_NAMESPACE_USING_DIRECTIVE

TEST(OBJSanityTests, LoadCube)
{
    UsdStageRefPtr stage = openAssetStage(assetDir + "SanityCube.obj");
    ASSERT_TRUE(stage);
}

// The -bm and -boost map options take one value each and do not drop the map they precede.
TEST(OBJSanityTests, MtlBumpMultiplierAndBoostKeepTheMap)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeSolidPng(tmp.path / "height.png", 2, 2, GfVec4f(0.5f, 0.5f, 0.5f, 1.0f));
    writeSolidPng(tmp.path / "color.png", 2, 2, GfVec4f(1.0f, 0.0f, 0.0f, 1.0f));
    writeFile(tmp.path / "options.mtl",
              "newmtl m\n"
              "Kd 0.8 0.8 0.8\n"
              "map_Kd -boost 1.5 color.png\n"
              "bump -bm 2 height.png\n");
    writeFile(tmp.path / "options.obj",
              "mtllib options.mtl\n"
              "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
              "vt 0 0\nvt 1 0\nvt 0 1\n"
              "usemtl m\n"
              "f 1/1 2/2 3/3\n");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "options.obj").string());
    ASSERT_TRUE(stage);

    UsdData imported;
    ASSERT_TRUE(readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), imported, "import"));
    EXPECT_TRUE(findTexturedBaseColor(imported));
    int normalMaps = 0;
    for (const OpenPbrMaterial& m : imported.openPbrMaterials) {
        normalMaps += m.geometry_normal.image >= 0 ? 1 : 0;
    }
    for (const Material& m : imported.materials) {
        normalMaps += m.normal.image >= 0 ? 1 : 0;
    }
    EXPECT_EQ(normalMaps, 1);
}

// The -bm multiplier changes the normal map baked from a bump map, and materials with the same
// bump map and multiplier share it.
TEST(OBJSanityTests, MtlBumpMultiplierBakesDistinctNormalMaps)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeSolidPng(tmp.path / "height.png", 2, 2, GfVec4f(0.5f, 0.5f, 0.5f, 1.0f));
    writeFile(tmp.path / "multiplier.mtl",
              "newmtl plain\nbump height.png\n"
              "newmtl strong\nbump -bm 2 height.png\n"
              "newmtl strongToo\nbump -bm 2 height.png\n");
    writeFile(tmp.path / "multiplier.obj",
              "mtllib multiplier.mtl\n"
              "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
              "usemtl plain\nf 1 2 3\n"
              "usemtl strong\nf 1 2 3\n"
              "usemtl strongToo\nf 1 2 3\n");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "multiplier.obj").string());
    ASSERT_TRUE(stage);

    UsdData imported;
    ASSERT_TRUE(readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), imported, "import"));
    auto normalImageOf = [&](const std::string& name) {
        for (const OpenPbrMaterial& m : imported.openPbrMaterials) {
            if (m.name == name) {
                return m.geometry_normal.image;
            }
        }
        for (const Material& m : imported.materials) {
            if (m.name == name) {
                return m.normal.image;
            }
        }
        return -1;
    };
    EXPECT_GE(normalImageOf("plain"), 0);
    EXPECT_GE(normalImageOf("strong"), 0);
    EXPECT_NE(normalImageOf("plain"), normalImageOf("strong"));
    EXPECT_EQ(normalImageOf("strong"), normalImageOf("strongToo"));
}

// The slope of the normal baked from a bump map is the height difference per texel times -bm.
TEST(OBJSanityTests, MtlBumpSlopeIsHeightDifferencePerTexel)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    // A ramp rising by 0.2 per texel
    Image height;
    ASSERT_TRUE(height.allocate(4, 1, 4));
    for (int x = 0; x < 4; ++x) {
        for (int c = 0; c < 3; ++c) {
            height.pixels[4 * x + c] = 0.2f * x;
        }
        height.pixels[4 * x + 3] = 1.0f;
    }
    ImageAsset heightAsset;
    heightAsset.format = ImageFormatPng;
    ASSERT_TRUE(height.write(heightAsset));
    writeFile(tmp.path / "ramp.png",
              std::string(heightAsset.image.begin(), heightAsset.image.end()));
    writeFile(tmp.path / "ramp.mtl",
              "newmtl plain\nbump ramp.png\nnewmtl strong\nbump -bm 2 ramp.png\n");
    writeFile(tmp.path / "ramp.obj",
              "mtllib ramp.mtl\n"
              "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
              "vt 0 0\nvt 1 0\nvt 0 1\n"
              "usemtl plain\nf 1/1 2/2 3/3\n"
              "usemtl strong\nf 1/1 2/2 3/3\n");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "ramp.obj").string());
    ASSERT_TRUE(stage);

    // The slope of each baked normal map, whose colors encode the normal as n / 2 + 0.5
    std::vector<float> slopes;
    std::set<std::string> files;
    for (const UsdPrim& prim : stage->Traverse()) {
        for (const UsdAttribute& attr : prim.GetAttributes()) {
            SdfAssetPath path;
            if (!attr.Get(&path) || path.GetAssetPath().find("bump2Normal") == std::string::npos ||
                !files.insert(path.GetAssetPath()).second) {
                continue;
            }
            std::shared_ptr<ArAsset> asset =
              ArGetResolver().OpenAsset(ArResolvedPath(path.GetResolvedPath()));
            ASSERT_TRUE(asset) << path.GetAssetPath();
            ImageAsset normalAsset;
            normalAsset.format = ImageFormatPng;
            std::shared_ptr<const char> bytes = asset->GetBuffer();
            normalAsset.image.assign(bytes.get(), bytes.get() + asset->GetSize());
            Image normal;
            ASSERT_TRUE(normal.read(normalAsset, 3));
            const float* n = &normal.pixels[3 * 2];
            slopes.push_back((0.5f - n[0]) / (n[2] - 0.5f));
        }
    }
    ASSERT_EQ(slopes.size(), 2u);
    std::sort(slopes.begin(), slopes.end());
    EXPECT_NEAR(slopes[0], 0.2f, 0.02f);
    EXPECT_NEAR(slopes[1], 0.2f * 2, 0.02f);
}
