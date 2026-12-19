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

// The illumination models 0 and 1 have no highlights, so their specular weight is 0.
TEST(OBJSanityTests, MtlIllumWithoutHighlights)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeFile(tmp.path / "illum.mtl",
              "newmtl color\nKd 0.5 0.5 0.5\nillum 0\n"
              "newmtl ambient\nKd 0.5 0.5 0.5\nillum 1\n"
              "newmtl highlight\nKd 0.5 0.5 0.5\nillum 2\n");
    writeFile(tmp.path / "illum.obj",
              "mtllib illum.mtl\n"
              "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
              "usemtl color\nf 1 2 3\n"
              "usemtl ambient\nf 1 2 3\n"
              "usemtl highlight\nf 1 2 3\n");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "illum.obj").string());
    ASSERT_TRUE(stage);

    UsdData imported;
    ASSERT_TRUE(readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), imported, "import"));
    auto specularWeight = [&](const std::string& name) {
        float weight = 1.0f;
        for (const OpenPbrMaterial& m : imported.openPbrMaterials) {
            if (m.name == name && m.specular_weight.value.IsHolding<float>()) {
                weight = m.specular_weight.value.UncheckedGet<float>();
            }
        }
        for (const Material& m : imported.materials) {
            if (m.name == name && m.specularLevel.value.IsHolding<float>()) {
                weight = m.specularLevel.value.UncheckedGet<float>();
            }
        }
        return weight;
    };
    EXPECT_FLOAT_EQ(specularWeight("color"), 0.0f);
    EXPECT_FLOAT_EQ(specularWeight("ambient"), 0.0f);
    EXPECT_FLOAT_EQ(specularWeight("highlight"), 1.0f);
}
