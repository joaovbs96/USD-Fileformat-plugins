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

// The PBR extension keywords Ps, Pc, Pcr and aniso reach the material.
TEST(OBJSanityTests, MtlPbrExtensionKeywords)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeFile(tmp.path / "ext.mtl",
              "newmtl m\n"
              "Pr 0.4\n"
              "Ps 0.25\n"
              "Pc 0.5\n"
              "Pcr 0.125\n"
              "aniso 0.75\n");
    writeFile(tmp.path / "ext.obj",
              "mtllib ext.mtl\n"
              "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
              "usemtl m\nf 1 2 3\n");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "ext.obj").string());
    ASSERT_TRUE(stage);

    UsdData imported;
    ASSERT_TRUE(readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), imported, "import"));
    ASSERT_EQ(imported.openPbrMaterials.size() + imported.materials.size(), 1u);
    if (!imported.openPbrMaterials.empty()) {
        const OpenPbrMaterial& m = imported.openPbrMaterials[0];
        EXPECT_FLOAT_EQ(m.fuzz_weight.value.GetWithDefault<float>(-1.0f), 0.25f);
        EXPECT_FLOAT_EQ(m.coat_weight.value.GetWithDefault<float>(-1.0f), 0.5f);
        EXPECT_FLOAT_EQ(m.coat_roughness.value.GetWithDefault<float>(-1.0f), 0.125f);
        EXPECT_FLOAT_EQ(m.specular_roughness_anisotropy.value.GetWithDefault<float>(-1.0f), 0.75f);
    } else {
        const Material& m = imported.materials[0];
        EXPECT_FLOAT_EQ(m.clearcoat.value.GetWithDefault<float>(-1.0f), 0.5f);
        EXPECT_FLOAT_EQ(m.clearcoatRoughness.value.GetWithDefault<float>(-1.0f), 0.125f);
        EXPECT_FLOAT_EQ(m.anisotropyLevel.value.GetWithDefault<float>(-1.0f), 0.75f);
    }
}
