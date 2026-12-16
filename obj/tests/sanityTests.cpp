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

// The -blendu and -imfchan map options consume their value and do not become part of the texture
// file name.
TEST(OBJSanityTests, MtlMapOptionValuesAreNotPartOfTheFileName)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeSolidPng(tmp.path / "color.png", 2, 2, GfVec4f(1.0f, 0.0f, 0.0f, 1.0f));
    writeSolidPng(tmp.path / "mask.png", 2, 2, GfVec4f(1.0f, 1.0f, 1.0f, 0.5f));
    writeFile(tmp.path / "values.mtl",
              "newmtl m\n"
              "map_Kd -blendu off color.png\n"
              "map_d -imfchan g mask.png\n");
    writeFile(tmp.path / "values.obj",
              "mtllib values.mtl\n"
              "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
              "vt 0 0\nvt 1 0\nvt 0 1\n"
              "usemtl m\nf 1/1 2/2 3/3\n");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "values.obj").string());
    ASSERT_TRUE(stage);

    UsdData imported;
    ASSERT_TRUE(readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), imported, "import"));
    EXPECT_TRUE(findTexturedBaseColor(imported));
    ASSERT_EQ(imported.openPbrMaterials.size() + imported.materials.size(), 1u);
    const Input& opacity = imported.openPbrMaterials.empty()
                             ? imported.materials[0].opacity
                             : imported.openPbrMaterials[0].geometry_opacity;
    EXPECT_GE(opacity.image, 0);
    ASSERT_LT(opacity.image, static_cast<int>(imported.images.size()));
    EXPECT_EQ(imported.images[opacity.image].uri.find(' '), std::string::npos)
      << imported.images[opacity.image].uri;
    EXPECT_EQ(opacity.channel, AdobeTokens->g);
}
