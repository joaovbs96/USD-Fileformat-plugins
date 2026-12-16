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

// Exporters write Ni 1 (or 0) for an unset index of refraction; it keeps the default instead.
TEST(OBJSanityTests, MtlUnsetIorKeepsDefault)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeFile(tmp.path / "ior.mtl",
              "newmtl one\nNi 1\n"
              "newmtl zero\nNi 0\n"
              "newmtl water\nNi 1.33\n"
              "newmtl dense\nNi 1.75\n");
    writeFile(tmp.path / "ior.obj",
              "mtllib ior.mtl\n"
              "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
              "usemtl one\nf 1 2 3\n"
              "usemtl zero\nf 1 2 3\n"
              "usemtl water\nf 1 2 3\n"
              "usemtl dense\nf 1 2 3\n");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "ior.obj").string());
    ASSERT_TRUE(stage);

    UsdData imported;
    ASSERT_TRUE(readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), imported, "import"));
    auto iorOf = [&](const std::string& name) {
        for (const OpenPbrMaterial& m : imported.openPbrMaterials) {
            if (m.name == name) {
                return m.specular_ior.value.GetWithDefault<float>(1.5f);
            }
        }
        for (const Material& m : imported.materials) {
            if (m.name == name) {
                return m.ior.value.GetWithDefault<float>(1.5f);
            }
        }
        return -1.0f;
    };
    EXPECT_FLOAT_EQ(iorOf("one"), 1.5f);
    EXPECT_FLOAT_EQ(iorOf("zero"), 1.5f);
    EXPECT_FLOAT_EQ(iorOf("water"), 1.33f);
    EXPECT_FLOAT_EQ(iorOf("dense"), 1.75f);
}
