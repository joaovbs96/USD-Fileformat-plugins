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

// A black Kd is written as the base color instead of leaving the surface shader's default.
TEST(OBJSanityTests, MtlBlackDiffuse)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeFile(tmp.path / "black.mtl",
              "newmtl black\nKd 0 0 0\nKe 1 1 1\n"
              "newmtl unset\nKe 1 1 1\n");
    writeFile(tmp.path / "black.obj",
              "mtllib black.mtl\n"
              "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
              "usemtl black\nf 1 2 3\n"
              "usemtl unset\nf 1 2 3\n");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "black.obj").string());
    ASSERT_TRUE(stage);

    UsdData imported;
    ASSERT_TRUE(readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), imported, "import"));
    auto baseColor = [&](const std::string& name) {
        for (const OpenPbrMaterial& m : imported.openPbrMaterials) {
            if (m.name == name) {
                return m.base_color.value;
            }
        }
        for (const Material& m : imported.materials) {
            if (m.name == name) {
                return m.diffuseColor.value;
            }
        }
        return VtValue();
    };
    EXPECT_EQ(baseColor("black"), VtValue(GfVec3f(0.0f)));
    EXPECT_TRUE(baseColor("unset").IsEmpty());
}
