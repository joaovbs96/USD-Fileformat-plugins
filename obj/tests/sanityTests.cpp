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
#include <fileformatutils/images.h>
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

// A map_d without an -imfchan option reads the alpha channel of an image that has one, and keeps
// the default channel for an image without alpha.
TEST(OBJSanityTests, MtlMapDReadsAlphaWhenPresent)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeSolidPng(tmp.path / "rgba.png", 2, 2, GfVec4f(1.0f, 0.0f, 0.0f, 0.5f));
    Image rgb;
    ASSERT_TRUE(rgb.allocate(2, 2, 3));
    ImageAsset rgbAsset;
    rgbAsset.format = ImageFormatPng;
    ASSERT_TRUE(rgb.write(rgbAsset));
    std::string rgbBytes(reinterpret_cast<const char*>(rgbAsset.image.data()),
                         rgbAsset.image.size());
    writeFile(tmp.path / "rgb.png", rgbBytes);
    writeFile(tmp.path / "cutout.mtl",
              "newmtl alpha\nKd 0.5 0.5 0.5\nmap_d rgba.png\n"
              "newmtl noalpha\nKd 0.5 0.5 0.5\nmap_d rgb.png\n");
    writeFile(tmp.path / "cutout.obj",
              "mtllib cutout.mtl\n"
              "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
              "vt 0 0\nvt 1 0\nvt 0 1\n"
              "usemtl alpha\nf 1/1 2/2 3/3\n"
              "usemtl noalpha\nf 1/1 2/2 3/3\n");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "cutout.obj").string());
    ASSERT_TRUE(stage);

    UsdData imported;
    ASSERT_TRUE(readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), imported, "import"));
    auto opacityChannel = [&](const std::string& name) {
        for (const OpenPbrMaterial& m : imported.openPbrMaterials) {
            if (m.name == name) {
                return m.geometry_opacity.channel;
            }
        }
        for (const Material& m : imported.materials) {
            if (m.name == name) {
                return m.opacity.channel;
            }
        }
        return TfToken();
    };
    EXPECT_EQ(opacityChannel("alpha"), AdobeTokens->a);
    EXPECT_EQ(opacityChannel("noalpha"), AdobeTokens->r);
}
