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

// Ke is the emitted color itself, so the OpenPBR emission luminance is 1.
TEST(OBJSanityTests, MtlEmissionIsNotScaled)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeFile(tmp.path / "emissive.mtl", "newmtl light\nKd 0 0 0\nKe 2 2 2\n");
    writeFile(tmp.path / "emissive.obj",
              "mtllib emissive.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nusemtl light\nf 1 2 3\n");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "emissive.obj").string());
    ASSERT_TRUE(stage);

    size_t shaderCount = 0;
    for (const UsdPrim& prim : stage->Traverse()) {
        UsdShadeShader shader(prim);
        TfToken id;
        if (!shader || !shader.GetShaderId(&id) || id != "ND_open_pbr_surface_surfaceshader") {
            continue;
        }
        shaderCount++;
        UsdShadeInput input = shader.GetInput(TfToken("emission_luminance"));
        ASSERT_TRUE(input);
        float luminance = 0.0f;
        for (const UsdAttribute& attr : input.GetValueProducingAttributes()) {
            attr.Get(&luminance);
        }
        EXPECT_FLOAT_EQ(luminance, 1.0f);
    }
    EXPECT_EQ(shaderCount, 1u);
}

// UsdPreviewSurface takes Ke as its emissive color, without the factor of ASM emission.
TEST(OBJSanityTests, MtlEmissionPreviewIsKe)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeFile(tmp.path / "emissive.mtl", "newmtl light\nKd 0 0 0\nKe 2 2 2\n");
    writeFile(tmp.path / "emissive.obj",
              "mtllib emissive.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nusemtl light\nf 1 2 3\n");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "emissive.obj").string());
    ASSERT_TRUE(stage);

    size_t shaderCount = 0;
    for (const UsdPrim& prim : stage->Traverse()) {
        UsdShadeShader shader(prim);
        TfToken id;
        if (!shader || !shader.GetShaderId(&id) || id != "UsdPreviewSurface") {
            continue;
        }
        shaderCount++;
        UsdShadeInput input = shader.GetInput(TfToken("emissiveColor"));
        ASSERT_TRUE(input);
        GfVec3f emission(0.0f);
        for (const UsdAttribute& attr : input.GetValueProducingAttributes()) {
            attr.Get(&emission);
        }
        EXPECT_FLOAT_EQ(emission[0], 2.0f);
    }
    EXPECT_EQ(shaderCount, 1u);
}
