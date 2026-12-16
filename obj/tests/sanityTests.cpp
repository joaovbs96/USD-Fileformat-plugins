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

// With the group options that merge groups into one mesh, every material used by the groups gets
// its own subset, as it does when the groups are kept as separate meshes.
TEST(OBJSanityTests, CombinedGroupsKeepOneSubsetPerMaterial)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeFile(tmp.path / "groups.mtl", "newmtl a\nKd 1 0 0\nnewmtl b\nKd 0 0 1\n");
    writeFile(tmp.path / "groups.obj",
              "mtllib groups.mtl\n"
              "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
              "g first\n"
              "usemtl a\nf 1 2 3\n"
              "usemtl b\nf 1 2 3\n"
              "usemtl a\nf 1 2 3\n"
              "g second\n"
              "usemtl b\nf 1 2 3\n");
    for (const char* option : { "combineGroups", "separateGroupsAsSubsets" }) {
        UsdStageRefPtr stage =
          openAssetStage((tmp.path / "groups.obj").string(), std::string("groupOptions=") + option);
        ASSERT_TRUE(stage) << option;

        UsdData imported;
        ASSERT_TRUE(readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), imported, "import"));
        ASSERT_EQ(imported.meshes.size(), 1u) << option;
        const std::vector<Subset>& subsets = imported.meshes[0].subsets;
        ASSERT_EQ(subsets.size(), 2u) << option;
        EXPECT_NE(subsets[0].material, subsets[1].material) << option;
        EXPECT_EQ(subsets[0].faces.size() + subsets[1].faces.size(), 4u) << option;
        EXPECT_EQ(subsets[0].faces.size(), 2u) << option;
    }
}
