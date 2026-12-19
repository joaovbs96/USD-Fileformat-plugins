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
#include <pxr/usd/usd/primRange.h>
#include <pxr/usd/usd/stage.h>
#include <pxr/usd/usdShade/material.h>

PXR_NAMESPACE_USING_DIRECTIVE

TEST(OBJSanityTests, LoadCube)
{
    UsdStageRefPtr stage = openAssetStage(assetDir + "SanityCube.obj");
    ASSERT_TRUE(stage);
}

// The OBJ and its material library are read through the asset resolver; both must load from a
// directory whose name contains a space.
TEST(OBJSanityTests, LoadMaterialLibraryFromDirectoryWithSpace)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    const std::filesystem::path dir = tmp.path / "asset dir";
    std::error_code ec;
    std::filesystem::create_directory(dir, ec);
    writeFile(dir / "mat.mtl", "newmtl red\nKd 1 0 0\n");
    writeFile(dir / "tri.obj", "mtllib mat.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nusemtl red\nf 1 2 3\n");

    UsdStageRefPtr stage = openAssetStage((dir / "tri.obj").string());
    ASSERT_TRUE(stage);
    size_t materialCount = 0;
    for (const UsdPrim& prim : stage->Traverse()) {
        if (prim.IsA<UsdShadeMaterial>()) {
            materialCount++;
        }
    }
    EXPECT_EQ(materialCount, 1u) << "material from the material library was not imported";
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

// map_bump is read as an alias of bump.
TEST(OBJSanityTests, MtlMapBumpIsBump)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeSolidPng(tmp.path / "height.png", 2, 2, GfVec4f(0.5f, 0.5f, 0.5f, 1.0f));
    writeFile(tmp.path / "bump.mtl",
              "newmtl bump\n"
              "Kd 0.8 0.8 0.8\n"
              "bump height.png\n"
              "newmtl mapBump\n"
              "Kd 0.8 0.8 0.8\n"
              "map_bump height.png\n");
    writeFile(tmp.path / "bump.obj",
              "mtllib bump.mtl\n"
              "v 0 0 0\nv 1 0 0\nv 1 1 0\nv 0 1 0\n"
              "vt 0 0\nvt 1 0\nvt 1 1\nvt 0 1\n"
              "usemtl bump\n"
              "f 1/1 2/2 3/3\n"
              "usemtl mapBump\n"
              "f 1/1 3/3 4/4\n");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "bump.obj").string());
    ASSERT_TRUE(stage);

    UsdData imported;
    ASSERT_TRUE(readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), imported, "import"));
    int normalMaps = 0;
    for (const OpenPbrMaterial& m : imported.openPbrMaterials) {
        normalMaps += m.geometry_normal.image >= 0 ? 1 : 0;
    }
    for (const Material& m : imported.materials) {
        normalMaps += m.normal.image >= 0 ? 1 : 0;
    }
    EXPECT_EQ(normalMaps, 2);
}
