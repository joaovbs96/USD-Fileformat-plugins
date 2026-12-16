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
#include <fstream>
#include <gtest/gtest.h>
#include <obj.h>
#include <pxr/usd/ar/asset.h>
#include <pxr/usd/ar/resolver.h>
#include <pxr/usd/sdf/assetPath.h>
#include <pxr/usd/usd/attribute.h>
#include <pxr/usd/usd/prim.h>
#include <pxr/usd/usd/stage.h>
#include <sstream>

PXR_NAMESPACE_USING_DIRECTIVE

TEST(OBJSanityTests, LoadCube)
{
    UsdStageRefPtr stage = openAssetStage(assetDir + "SanityCube.obj");
    ASSERT_TRUE(stage);
}

// The transmission filter is written as Tf; Tr is the transparency keyword.
TEST(OBJSanityTests, WriteMtlTransmissionFilterAsTf)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    Obj obj;
    ObjMaterial material("m");
    material.tf = GfVec3f(0.25f, 0.5f, 0.75f);
    obj.materials.push_back(material);
    ObjMaterialLibrary library;
    library.filename = "filter.mtl";
    library.materials.push_back(0);
    obj.libraries.push_back(library);
    ASSERT_TRUE(writeObj(obj, (tmp.path / "filter.obj").string(), false));

    std::ifstream file(tmp.path / "filter.mtl");
    std::stringstream text;
    text << file.rdbuf();
    EXPECT_NE(text.str().find("Tf 0.25 0.5 0.75"), std::string::npos) << text.str();
    EXPECT_EQ(text.str().find("Tr "), std::string::npos) << text.str();
}
