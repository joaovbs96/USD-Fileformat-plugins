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

// An MTL keyword must not match the start of a longer one: "d" is not "disp" or "decal", and the
// "-t" map option is not "-texres".
TEST(OBJSanityTests, MtlKeywordsMatchWholeWords)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeSolidPng(tmp.path / "checker.png", 2, 2, GfVec4f(1.0f, 0.0f, 0.0f, 1.0f));
    writeFile(tmp.path / "keywords.mtl",
              "newmtl m\n"
              "Kd 0.8 0.8 0.8\n"
              "map_Kd -texres 512 checker.png\n"
              "d 0.5\n"
              "disp checker.png\n"
              "decal checker.png\n");
    writeFile(tmp.path / "keywords.obj",
              "mtllib keywords.mtl\n"
              "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
              "vt 0 0\nvt 1 0\nvt 0 1\n"
              "usemtl m\n"
              "f 1/1 2/2 3/3\n");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "keywords.obj").string());
    ASSERT_TRUE(stage);

    UsdData imported;
    ASSERT_TRUE(readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), imported, "import"));
    EXPECT_TRUE(findTexturedBaseColor(imported));

    float opacity = -1.0f;
    for (const OpenPbrMaterial& m : imported.openPbrMaterials) {
        if (m.geometry_opacity.value.IsHolding<float>()) {
            opacity = m.geometry_opacity.value.UncheckedGet<float>();
        }
    }
    for (const Material& m : imported.materials) {
        if (m.opacity.value.IsHolding<float>()) {
            opacity = m.opacity.value.UncheckedGet<float>();
        }
    }
    EXPECT_FLOAT_EQ(opacity, 0.5f);
}

// The disp map becomes the displacement of the material, scaled and offset by -mm.
TEST(OBJSanityTests, MtlDispIsDisplacement)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeSolidPng(tmp.path / "height.png", 2, 2, GfVec4f(0.5f, 0.5f, 0.5f, 1.0f));
    writeFile(tmp.path / "disp.mtl",
              "newmtl flat\nKd 0.8 0.8 0.8\n"
              "newmtl displaced\nKd 0.8 0.8 0.8\ndisp -mm 0.1 0.3 height.png\n");
    writeFile(tmp.path / "disp.obj",
              "mtllib disp.mtl\n"
              "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
              "vt 0 0\nvt 1 0\nvt 0 1\n"
              "usemtl flat\nf 1/1 2/2 3/3\n"
              "usemtl displaced\nf 1/1 2/2 3/3\n");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "disp.obj").string());
    ASSERT_TRUE(stage);

    UsdData imported;
    ASSERT_TRUE(readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), imported, "import"));
    auto displacement = [&](const std::string& name) {
        for (const OpenPbrMaterial& m : imported.openPbrMaterials) {
            if (m.name == name) {
                return m.displacement;
            }
        }
        for (const Material& m : imported.materials) {
            if (m.name == name) {
                return m.displacement;
            }
        }
        return Input();
    };
    EXPECT_TRUE(displacement("flat").isEmpty());
    const Input height = displacement("displaced");
    EXPECT_GE(height.image, 0);
    EXPECT_FLOAT_EQ(height.scale[0], 0.3f);
    EXPECT_FLOAT_EQ(height.bias[0], 0.1f);
}
