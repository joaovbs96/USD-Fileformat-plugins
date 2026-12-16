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
#include <pxr/base/tf/diagnosticMgr.h>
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

namespace {
// Counts the warnings whose text contains a given string while it is alive.
class WarningCounter : public TfDiagnosticMgr::Delegate
{
public:
    explicit WarningCounter(std::string text)
      : _text(std::move(text))
    {
        TfDiagnosticMgr::GetInstance().AddDelegate(this);
    }
    ~WarningCounter() override { TfDiagnosticMgr::GetInstance().RemoveDelegate(this); }
    void IssueError(const TfError&) override {}
    void IssueFatalError(const TfCallContext&, const std::string&) override {}
    void IssueStatus(const TfStatus&) override {}
    void IssueWarning(const TfWarning& warning) override
    {
        if (warning.GetCommentary().find(_text) != std::string::npos) {
            count++;
        }
    }
    int count = 0;

private:
    std::string _text;
};
} // namespace

// A Phong material with specular and shininess maps gets a baked roughness map. Without image
// export the baked images are only computed on request, so importing must not warn about writing
// them empty.
TEST(OBJSanityTests, PhongMapsImportWithoutImageWarnings)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeSolidPng(tmp.path / "specular.png", 2, 2, GfVec4f(0.5f, 0.5f, 0.5f, 1.0f));
    writeSolidPng(tmp.path / "shininess.png", 2, 2, GfVec4f(0.25f, 0.25f, 0.25f, 1.0f));
    writeFile(tmp.path / "phong.mtl",
              "newmtl m\n"
              "Kd 0.8 0.8 0.8\n"
              "Ks 0.5 0.5 0.5\n"
              "Ns 200\n"
              "map_Ks specular.png\n"
              "map_Ns shininess.png\n");
    writeFile(tmp.path / "phong.obj",
              "mtllib phong.mtl\n"
              "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
              "vt 0 0\nvt 1 0\nvt 0 1\n"
              "usemtl m\n"
              "f 1/1 2/2 3/3\n");

    WarningCounter invalidImages("invalid Image");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "phong.obj").string());
    ASSERT_TRUE(stage);
    EXPECT_EQ(invalidImages.count, 0);

    UsdData imported;
    ASSERT_TRUE(readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), imported, "import"));
    int roughnessMaps = 0;
    for (const OpenPbrMaterial& m : imported.openPbrMaterials) {
        roughnessMaps += m.specular_roughness.image >= 0 ? 1 : 0;
    }
    for (const Material& m : imported.materials) {
        roughnessMaps += m.roughness.image >= 0 ? 1 : 0;
    }
    EXPECT_EQ(roughnessMaps, 1);
}
