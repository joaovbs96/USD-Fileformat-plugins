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
#include <fileformatutils/layerRead.h>
#include <fileformatutils/test.h>
#include <gtest/gtest.h>
#include <pxr/usd/ar/asset.h>
#include <pxr/usd/ar/resolver.h>
#include <pxr/usd/sdf/assetPath.h>
#include <pxr/usd/usd/attribute.h>
#include <pxr/usd/usd/prim.h>
#include <pxr/usd/usd/stage.h>

PXR_NAMESPACE_USING_DIRECTIVE

TEST(OBJSanityTests, LoadCube)
{
    UsdStageRefPtr stage = openAssetStage(assetDir + "SanityCube.obj");
    ASSERT_TRUE(stage);
}

// A single Tr value is the transparency; d wins over it in either order, and a three value Tr is
// the transmission filter written by older versions of the plugin.
TEST(OBJSanityTests, MtlTrIsTransparency)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeFile(tmp.path / "tr.mtl",
              "newmtl onlyTr\n"
              "Tr 0.25\n"
              "newmtl dThenTr\n"
              "d 0.5\n"
              "Tr 0.9\n"
              "newmtl trThenD\n"
              "Tr 0.9\n"
              "d 0.5\n"
              "newmtl legacyTr\n"
              "Tr 0.2 0.4 0.6\n");
    writeFile(tmp.path / "tr.obj",
              "mtllib tr.mtl\n"
              "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
              "usemtl onlyTr\nf 1 2 3\n"
              "usemtl dThenTr\nf 1 2 3\n"
              "usemtl trThenD\nf 1 2 3\n"
              "usemtl legacyTr\nf 1 2 3\n");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "tr.obj").string());
    ASSERT_TRUE(stage);

    UsdData imported;
    ASSERT_TRUE(readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), imported, "import"));
    auto opacityOf = [&](const std::string& name) {
        for (const OpenPbrMaterial& m : imported.openPbrMaterials) {
            if (m.name == name) {
                return m.geometry_opacity.value.GetWithDefault<float>(1.0f);
            }
        }
        for (const Material& m : imported.materials) {
            if (m.name == name) {
                return m.opacity.value.GetWithDefault<float>(1.0f);
            }
        }
        return -1.0f;
    };
    EXPECT_FLOAT_EQ(opacityOf("onlyTr"), 0.75f);
    EXPECT_FLOAT_EQ(opacityOf("dThenTr"), 0.5f);
    EXPECT_FLOAT_EQ(opacityOf("trThenD"), 0.5f);
    EXPECT_FLOAT_EQ(opacityOf("legacyTr"), 1.0f);
}
