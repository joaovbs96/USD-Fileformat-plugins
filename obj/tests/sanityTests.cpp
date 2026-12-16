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

// The refraction illumination models make a material transmissive and Tf tints the transmitted
// light. Models 4 and 9 take the transmission from the dissolve instead of cutting the surface out.
TEST(OBJSanityTests, MtlIllumGlassBecomesTransmission)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeFile(tmp.path / "glass.mtl",
              "newmtl refracting\nKd 0 0 0\nTf 0.6 1 0.6\nillum 7\n"
              "newmtl dissolving\nKd 0.2 0.2 0.8\nd 0.3\nillum 4\n"
              "newmtl plain\nKd 0.5 0.5 0.5\nTf 0.6 1 0.6\nd 0.3\nillum 2\n");
    writeFile(tmp.path / "glass.obj",
              "mtllib glass.mtl\n"
              "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
              "usemtl refracting\nf 1 2 3\n"
              "usemtl dissolving\nf 1 2 3\n"
              "usemtl plain\nf 1 2 3\n");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "glass.obj").string());
    ASSERT_TRUE(stage);

    UsdData imported;
    ASSERT_TRUE(readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), imported, "import"));

    struct Glass
    {
        float transmission = 0.0f;
        GfVec3f tint = GfVec3f(1.0f);
        float opacity = 1.0f;
    };
    auto find = [&](const std::string& name) {
        Glass g;
        auto get = [](const Input& in, auto& out) {
            if (in.value.IsHolding<std::decay_t<decltype(out)>>()) {
                out = in.value.UncheckedGet<std::decay_t<decltype(out)>>();
            }
        };
        for (const OpenPbrMaterial& m : imported.openPbrMaterials) {
            if (m.name == name) {
                get(m.transmission_weight, g.transmission);
                get(m.transmission_color, g.tint);
                get(m.geometry_opacity, g.opacity);
            }
        }
        for (const Material& m : imported.materials) {
            if (m.name == name) {
                get(m.transmission, g.transmission);
                get(m.absorptionColor, g.tint);
                get(m.opacity, g.opacity);
            }
        }
        return g;
    };

    const Glass refracting = find("refracting");
    EXPECT_FLOAT_EQ(refracting.transmission, 1.0f);
    EXPECT_EQ(refracting.tint, GfVec3f(0.6f, 1.0f, 0.6f));

    const Glass dissolving = find("dissolving");
    EXPECT_FLOAT_EQ(dissolving.transmission, 0.7f);
    EXPECT_FLOAT_EQ(dissolving.opacity, 1.0f);

    const Glass plain = find("plain");
    EXPECT_FLOAT_EQ(plain.transmission, 0.0f);
    EXPECT_EQ(plain.tint, GfVec3f(1.0f));
    EXPECT_FLOAT_EQ(plain.opacity, 0.3f);
}
