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
#include <pxr/usd/usdShade/shader.h>

PXR_NAMESPACE_USING_DIRECTIVE

TEST(OBJSanityTests, LoadCube)
{
    UsdStageRefPtr stage = openAssetStage(assetDir + "SanityCube.obj");
    ASSERT_TRUE(stage);
}

// A missing texture is ignored, so the material keeps its factor.
TEST(OBJSanityTests, MissingTextureKeepsFactor)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeFile(tmp.path / "missing.mtl", "newmtl textured\nKd 0.2 0.4 0.6\nmap_Kd missing.png\n");
    writeFile(tmp.path / "missing.obj",
              "mtllib missing.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nusemtl textured\nf 1 2 3\n");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "missing.obj").string());
    ASSERT_TRUE(stage);
    size_t shaderCount = 0;
    for (const UsdPrim& prim : stage->Traverse()) {
        UsdShadeShader shader(prim);
        TfToken id;
        if (!shader || !shader.GetShaderId(&id)) {
            continue;
        }
        EXPECT_NE(id, TfToken("UsdUVTexture")) << prim.GetPath().GetString();
        if (id != "ND_open_pbr_surface_surfaceshader") {
            continue;
        }
        shaderCount++;
        UsdShadeInput input = shader.GetInput(TfToken("base_color"));
        ASSERT_TRUE(input);
        GfVec3f baseColor(0.0f);
        for (const UsdAttribute& attr : input.GetValueProducingAttributes()) {
            attr.Get(&baseColor);
        }
        EXPECT_NEAR(baseColor[0], 0.2f, 1e-6f);
        EXPECT_NEAR(baseColor[1], 0.4f, 1e-6f);
        EXPECT_NEAR(baseColor[2], 0.6f, 1e-6f);
    }
    EXPECT_EQ(shaderCount, 1u);
}
