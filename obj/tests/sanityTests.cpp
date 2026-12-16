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

// Map options the parser does not interpret are skipped by their argument count and do not drop
// the map. An option outside the specification takes the last token of the line as the file name.
TEST(OBJSanityTests, MtlUnknownMapOptionsKeepTheMap)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeSolidPng(tmp.path / "height.png", 2, 2, GfVec4f(0.5f, 0.5f, 0.5f, 1.0f));
    writeSolidPng(tmp.path / "color.png", 2, 2, GfVec4f(1.0f, 0.0f, 0.0f, 1.0f));
    writeFile(tmp.path / "options.mtl",
              "newmtl m\n"
              "Kd 0.8 0.8 0.8\n"
              "map_Kd -unknownoption 1 2 color.png\n"
              "bump -bm 2 -texres 64 height.png\n");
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
