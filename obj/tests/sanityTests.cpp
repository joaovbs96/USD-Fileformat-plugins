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
