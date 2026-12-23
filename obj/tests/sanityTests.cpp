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
#include <algorithm>
#include <common_gtest_args.h>
#include <common_gtest_fs.h>
#include <fileformatutils/layerRead.h>
#include <fileformatutils/images.h>
#include <fileformatutils/test.h>
#include <fstream>
#include <gtest/gtest.h>
#include <map>
#include <obj.h>
#include <pxr/base/tf/diagnosticMgr.h>
#include <pxr/usd/ar/asset.h>
#include <pxr/usd/ar/resolver.h>
#include <pxr/usd/sdf/assetPath.h>
#include <pxr/usd/usd/attribute.h>
#include <pxr/usd/usd/prim.h>
#include <pxr/usd/usd/primRange.h>
#include <pxr/usd/usd/stage.h>
#include <pxr/usd/usdGeom/mesh.h>
#include <pxr/usd/usdShade/material.h>
#include <pxr/usd/usdShade/shader.h>
#include <set>
#include <sstream>
#include <tuple>

PXR_NAMESPACE_USING_DIRECTIVE

TEST(OBJSanityTests, LoadCube)
{
    UsdStageRefPtr stage = openAssetStage(assetDir + "SanityCube.obj");
    ASSERT_TRUE(stage);
}

// Tabs separate values as spaces do, lines can be indented, and vt can have a single value.
TEST(OBJSanityTests, TabsIndentsAndSingleTexCoord)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeFile(tmp.path / "spaces.obj",
              "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
              "vt 0.5 0\nvt 1 0\nvt 0 1\n"
              "vn 0 0 1\n"
              "f 1/1/1 2/2/1 3/3/1\n");
    writeFile(tmp.path / "tabs.obj",
              "v\t0\t0\t0\n\tv 1 0\t0\n  v 0 1 0\t\n"
              "vt\t0.5\nvt 1\t0\n vt 0 1\n"
              "vn\t0\t0\t1\n"
              " f\t1/1/1\t2/2/1 \t3/3/1\n");
    auto readMesh = [&](const char* name) {
        VtVec3fArray points;
        VtVec2fArray uvs;
        VtIntArray indices;
        if (UsdStageRefPtr stage = openAssetStage((tmp.path / name).string())) {
            for (const UsdPrim& prim : stage->Traverse()) {
                if (prim.IsA<UsdGeomMesh>()) {
                    prim.GetAttribute(TfToken("points")).Get(&points);
                    prim.GetAttribute(TfToken("primvars:st")).Get(&uvs);
                    prim.GetAttribute(TfToken("faceVertexIndices")).Get(&indices);
                }
            }
        }
        return std::make_tuple(points, uvs, indices);
    };
    const auto expected = readMesh("spaces.obj");
    EXPECT_EQ(std::get<0>(expected).size(), 3u);
    EXPECT_EQ(std::get<1>(expected).size(), 3u);
    EXPECT_TRUE(readMesh("tabs.obj") == expected);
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

// One mtllib line may list several material libraries. A file name may contain spaces. A material
// that two of them define is the one of the first.
TEST(OBJSanityTests, MtllibListsSeveralFiles)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeFile(tmp.path / "first.mtl", "newmtl red\nPr 0.25\nnewmtl both\nPr 0.5\n");
    writeFile(tmp.path / "the second.mtl", "newmtl both\nPm 1\nnewmtl blue\nPr 0.75\n");
    writeFile(tmp.path / "two.obj",
              "mtllib first.mtl the second.mtl\n"
              "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
              "usemtl red\nf 1 2 3\n"
              "usemtl blue\nf 3 2 1\n"
              "usemtl both\nf 2 3 1\n");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "two.obj").string());
    ASSERT_TRUE(stage);

    UsdData imported;
    ASSERT_TRUE(readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), imported, "import"));
    std::map<std::string, float> roughness;
    std::map<std::string, float> metallic;
    for (const OpenPbrMaterial& m : imported.openPbrMaterials) {
        roughness[m.name] = m.specular_roughness.value.GetWithDefault<float>(-1.0f);
        metallic[m.name] = m.base_metalness.value.GetWithDefault<float>(0.0f);
    }
    for (const Material& m : imported.materials) {
        roughness[m.name] = m.roughness.value.GetWithDefault<float>(-1.0f);
        metallic[m.name] = m.metallic.value.GetWithDefault<float>(0.0f);
    }
    ASSERT_EQ(roughness.size(), 3u);
    EXPECT_FLOAT_EQ(roughness["red"], 0.25f);
    EXPECT_FLOAT_EQ(roughness["blue"], 0.75f);
    EXPECT_FLOAT_EQ(roughness["both"], 0.5f);
    EXPECT_FLOAT_EQ(metallic["both"], 0.0f);
}

// The maps of a material library in another folder are looked for beside it, then beside the OBJ.
TEST(OBJSanityTests, MtlMapsBesideTheMaterialLibrary)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    std::filesystem::create_directories(tmp.path / "materials");
    std::filesystem::create_directories(tmp.path / "textures");
    writeSolidPng(tmp.path / "materials" / "beside.png", 2, 2, GfVec4f(1.0f, 0.0f, 0.0f, 1.0f));
    writeSolidPng(tmp.path / "beside.png", 2, 2, GfVec4f(0.0f, 0.0f, 0.0f, 1.0f));
    writeSolidPng(tmp.path / "textures" / "above.png", 2, 2, GfVec4f(1.0f, 0.0f, 0.0f, 1.0f));
    writeSolidPng(tmp.path / "root.png", 2, 2, GfVec4f(1.0f, 0.0f, 0.0f, 1.0f));
    writeFile(tmp.path / "materials" / "maps.mtl",
              "newmtl beside\nmap_Kd beside.png\n"
              "newmtl above\nmap_Kd ../textures/above.png\n"
              "newmtl root\nmap_Kd root.png\n");
    writeFile(tmp.path / "maps.obj",
              "mtllib materials/maps.mtl\n"
              "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
              "vt 0 0\nvt 1 0\nvt 0 1\n"
              "usemtl beside\nf 1/1 2/2 3/3\n"
              "usemtl above\nf 1/1 2/2 3/3\n"
              "usemtl root\nf 1/1 2/2 3/3\n");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "maps.obj").string());
    ASSERT_TRUE(stage);

    UsdData imported;
    ASSERT_TRUE(readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), imported, "import"));
    std::map<std::string, int> textures;
    for (const OpenPbrMaterial& m : imported.openPbrMaterials) {
        textures[m.name] = m.base_color.image;
    }
    for (const Material& m : imported.materials) {
        textures[m.name] = m.diffuseColor.image;
    }
    ASSERT_EQ(textures.size(), 3u);
    for (const auto& [name, index] : textures) {
        SCOPED_TRACE(name);
        ASSERT_GE(index, 0);
        Image image;
        ASSERT_TRUE(image.read(imported.images[index]));
        EXPECT_FLOAT_EQ(image.pixels[0], 1.0f);
    }
}

// An MTL keyword must not match the start of a longer one: "d" is not "disp" or "decal", and the
// "-t" map option is not "-texres".
TEST(OBJSanityTests, MtlKeywordsMatchWholeWords)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeSolidPng(tmp.path / "checker.png", 2, 2, GfVec4f(1.0f, 0.0f, 0.0f, 1.0f));
    writeFile(tmp.path / "keywords.mtl",
              "newmtl m\n"
              "Kd 0.8 0.8 0.8\n"
              "map_Kd -texres 512 checker.png\n"
              "d 0.5\n"
              "disp checker.png\n"
              "decal checker.png\n");
    writeFile(tmp.path / "keywords.obj",
              "mtllib keywords.mtl\n"
              "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
              "vt 0 0\nvt 1 0\nvt 0 1\n"
              "usemtl m\n"
              "f 1/1 2/2 3/3\n");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "keywords.obj").string());
    ASSERT_TRUE(stage);

    UsdData imported;
    ASSERT_TRUE(readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), imported, "import"));
    EXPECT_TRUE(findTexturedBaseColor(imported));

    float opacity = -1.0f;
    for (const OpenPbrMaterial& m : imported.openPbrMaterials) {
        if (m.geometry_opacity.value.IsHolding<float>()) {
            opacity = m.geometry_opacity.value.UncheckedGet<float>();
        }
    }
    for (const Material& m : imported.materials) {
        if (m.opacity.value.IsHolding<float>()) {
            opacity = m.opacity.value.UncheckedGet<float>();
        }
    }
    EXPECT_FLOAT_EQ(opacity, 0.5f);
}

// Textures of the same file name in different folders stay two textures.
TEST(OBJSanityTests, TexturesWithTheSameNameStayApart)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    std::filesystem::create_directories(tmp.path / "red");
    std::filesystem::create_directories(tmp.path / "blue");
    writeSolidPng(tmp.path / "red" / "color.png", 2, 2, GfVec4f(1.0f, 0.0f, 0.0f, 1.0f));
    writeSolidPng(tmp.path / "blue" / "color.png", 2, 2, GfVec4f(0.0f, 0.0f, 1.0f, 1.0f));
    writeFile(tmp.path / "two.mtl",
              "newmtl red\nmap_Kd red/color.png\n"
              "newmtl blue\nmap_Kd blue/color.png\n");
    writeFile(tmp.path / "two.obj",
              "mtllib two.mtl\n"
              "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
              "vt 0 0\nvt 1 0\nvt 0 1\n"
              "usemtl red\nf 1/1 2/2 3/3\n"
              "usemtl blue\nf 1/1 2/2 3/3\n");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "two.obj").string());
    ASSERT_TRUE(stage);

    UsdData imported;
    ASSERT_TRUE(readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), imported, "import"));
    std::map<std::string, int> textures;
    for (const OpenPbrMaterial& m : imported.openPbrMaterials) {
        textures[m.name] = m.base_color.image;
    }
    for (const Material& m : imported.materials) {
        textures[m.name] = m.diffuseColor.image;
    }
    ASSERT_EQ(textures.size(), 2u);
    for (const auto& [name, index] : textures) {
        SCOPED_TRACE(name);
        ASSERT_GE(index, 0);
        Image image;
        ASSERT_TRUE(image.read(imported.images[index]));
        EXPECT_FLOAT_EQ(image.pixels[0], name == "red" ? 1.0f : 0.0f);
    }
}

// map_bump is read as an alias of bump.
TEST(OBJSanityTests, MtlMapBumpIsBump)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeSolidPng(tmp.path / "height.png", 2, 2, GfVec4f(0.5f, 0.5f, 0.5f, 1.0f));
    writeFile(tmp.path / "bump.mtl",
              "newmtl bump\n"
              "Kd 0.8 0.8 0.8\n"
              "bump height.png\n"
              "newmtl mapBump\n"
              "Kd 0.8 0.8 0.8\n"
              "map_bump height.png\n");
    writeFile(tmp.path / "bump.obj",
              "mtllib bump.mtl\n"
              "v 0 0 0\nv 1 0 0\nv 1 1 0\nv 0 1 0\n"
              "vt 0 0\nvt 1 0\nvt 1 1\nvt 0 1\n"
              "usemtl bump\n"
              "f 1/1 2/2 3/3\n"
              "usemtl mapBump\n"
              "f 1/1 3/3 4/4\n");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "bump.obj").string());
    ASSERT_TRUE(stage);

    UsdData imported;
    ASSERT_TRUE(readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), imported, "import"));
    int normalMaps = 0;
    for (const OpenPbrMaterial& m : imported.openPbrMaterials) {
        normalMaps += m.geometry_normal.image >= 0 ? 1 : 0;
    }
    for (const Material& m : imported.materials) {
        normalMaps += m.normal.image >= 0 ? 1 : 0;
    }
    EXPECT_EQ(normalMaps, 2);
}

// The -bm and -boost map options take one value each and do not drop the map they precede.
TEST(OBJSanityTests, MtlBumpMultiplierAndBoostKeepTheMap)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeSolidPng(tmp.path / "height.png", 2, 2, GfVec4f(0.5f, 0.5f, 0.5f, 1.0f));
    writeSolidPng(tmp.path / "color.png", 2, 2, GfVec4f(1.0f, 0.0f, 0.0f, 1.0f));
    writeFile(tmp.path / "options.mtl",
              "newmtl m\n"
              "Kd 0.8 0.8 0.8\n"
              "map_Kd -boost 1.5 color.png\n"
              "bump -bm 2 height.png\n");
    writeFile(tmp.path / "options.obj",
              "mtllib options.mtl\n"
              "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
              "vt 0 0\nvt 1 0\nvt 0 1\n"
              "usemtl m\n"
              "f 1/1 2/2 3/3\n");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "options.obj").string());
    ASSERT_TRUE(stage);

    UsdData imported;
    ASSERT_TRUE(readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), imported, "import"));
    EXPECT_TRUE(findTexturedBaseColor(imported));
    int normalMaps = 0;
    for (const OpenPbrMaterial& m : imported.openPbrMaterials) {
        normalMaps += m.geometry_normal.image >= 0 ? 1 : 0;
    }
    for (const Material& m : imported.materials) {
        normalMaps += m.normal.image >= 0 ? 1 : 0;
    }
    EXPECT_EQ(normalMaps, 1);
}

// The -bm multiplier changes the normal map baked from a bump map, and materials with the same
// bump map and multiplier share it.
TEST(OBJSanityTests, MtlBumpMultiplierBakesDistinctNormalMaps)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeSolidPng(tmp.path / "height.png", 2, 2, GfVec4f(0.5f, 0.5f, 0.5f, 1.0f));
    writeFile(tmp.path / "multiplier.mtl",
              "newmtl plain\nbump height.png\n"
              "newmtl strong\nbump -bm 2 height.png\n"
              "newmtl strongToo\nbump -bm 2 height.png\n");
    writeFile(tmp.path / "multiplier.obj",
              "mtllib multiplier.mtl\n"
              "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
              "usemtl plain\nf 1 2 3\n"
              "usemtl strong\nf 1 2 3\n"
              "usemtl strongToo\nf 1 2 3\n");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "multiplier.obj").string());
    ASSERT_TRUE(stage);

    UsdData imported;
    ASSERT_TRUE(readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), imported, "import"));
    auto normalImageOf = [&](const std::string& name) {
        for (const OpenPbrMaterial& m : imported.openPbrMaterials) {
            if (m.name == name) {
                return m.geometry_normal.image;
            }
        }
        for (const Material& m : imported.materials) {
            if (m.name == name) {
                return m.normal.image;
            }
        }
        return -1;
    };
    EXPECT_GE(normalImageOf("plain"), 0);
    EXPECT_GE(normalImageOf("strong"), 0);
    EXPECT_NE(normalImageOf("plain"), normalImageOf("strong"));
    EXPECT_EQ(normalImageOf("strong"), normalImageOf("strongToo"));
}

// The slope of the normal baked from a bump map is the height difference per texel times -bm.
TEST(OBJSanityTests, MtlBumpSlopeIsHeightDifferencePerTexel)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    // A ramp rising by 0.2 per texel
    Image height;
    ASSERT_TRUE(height.allocate(4, 1, 4));
    for (int x = 0; x < 4; ++x) {
        for (int c = 0; c < 3; ++c) {
            height.pixels[4 * x + c] = 0.2f * x;
        }
        height.pixels[4 * x + 3] = 1.0f;
    }
    ImageAsset heightAsset;
    heightAsset.format = ImageFormatPng;
    ASSERT_TRUE(height.write(heightAsset));
    writeFile(tmp.path / "ramp.png",
              std::string(heightAsset.image.begin(), heightAsset.image.end()));
    writeFile(tmp.path / "ramp.mtl",
              "newmtl plain\nbump ramp.png\nnewmtl strong\nbump -bm 2 ramp.png\n");
    // The map read from the package is of the first definition too
    writeFile(tmp.path / "later.mtl", "newmtl strong\nbump -bm 4 ramp.png\n");
    writeFile(tmp.path / "ramp.obj",
              "mtllib ramp.mtl later.mtl\n"
              "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
              "vt 0 0\nvt 1 0\nvt 0 1\n"
              "usemtl plain\nf 1/1 2/2 3/3\n"
              "usemtl strong\nf 1/1 2/2 3/3\n");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "ramp.obj").string());
    ASSERT_TRUE(stage);

    // The slope of each baked normal map, whose colors encode the normal as n / 2 + 0.5
    std::vector<float> slopes;
    std::set<std::string> files;
    for (const UsdPrim& prim : stage->Traverse()) {
        for (const UsdAttribute& attr : prim.GetAttributes()) {
            SdfAssetPath path;
            if (!attr.Get(&path) || path.GetAssetPath().find("bump2Normal") == std::string::npos ||
                !files.insert(path.GetAssetPath()).second) {
                continue;
            }
            std::shared_ptr<ArAsset> asset =
              ArGetResolver().OpenAsset(ArResolvedPath(path.GetResolvedPath()));
            ASSERT_TRUE(asset) << path.GetAssetPath();
            ImageAsset normalAsset;
            normalAsset.format = ImageFormatPng;
            std::shared_ptr<const char> bytes = asset->GetBuffer();
            normalAsset.image.assign(bytes.get(), bytes.get() + asset->GetSize());
            Image normal;
            ASSERT_TRUE(normal.read(normalAsset, 3));
            const float* n = &normal.pixels[3 * 2];
            slopes.push_back((0.5f - n[0]) / (n[2] - 0.5f));
        }
    }
    ASSERT_EQ(slopes.size(), 2u);
    std::sort(slopes.begin(), slopes.end());
    EXPECT_NEAR(slopes[0], 0.2f, 0.02f);
    EXPECT_NEAR(slopes[1], 0.2f * 2, 0.02f);
}

// Map options the parser does not interpret are skipped by their argument count and do not drop
// the map. An option outside the specification takes the last token of the line as the file name.
TEST(OBJSanityTests, MtlUnknownMapOptionsKeepTheMap)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeSolidPng(tmp.path / "height.png", 2, 2, GfVec4f(0.5f, 0.5f, 0.5f, 1.0f));
    writeSolidPng(tmp.path / "color.png", 2, 2, GfVec4f(1.0f, 0.0f, 0.0f, 1.0f));
    writeFile(tmp.path / "options.mtl",
              "newmtl m\n"
              "Kd 0.8 0.8 0.8\n"
              "map_Kd -unknownoption 1 2 color.png\n"
              "bump -bm 2 -texres 64 height.png\n");
    writeFile(tmp.path / "options.obj",
              "mtllib options.mtl\n"
              "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
              "vt 0 0\nvt 1 0\nvt 0 1\n"
              "usemtl m\n"
              "f 1/1 2/2 3/3\n");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "options.obj").string());
    ASSERT_TRUE(stage);

    UsdData imported;
    ASSERT_TRUE(readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), imported, "import"));
    EXPECT_TRUE(findTexturedBaseColor(imported));
    int normalMaps = 0;
    for (const OpenPbrMaterial& m : imported.openPbrMaterials) {
        normalMaps += m.geometry_normal.image >= 0 ? 1 : 0;
    }
    for (const Material& m : imported.materials) {
        normalMaps += m.normal.image >= 0 ? 1 : 0;
    }
    EXPECT_EQ(normalMaps, 1);
}

// The -blendu and -imfchan map options consume their value and do not become part of the texture
// file name.
TEST(OBJSanityTests, MtlMapOptionValuesAreNotPartOfTheFileName)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeSolidPng(tmp.path / "color.png", 2, 2, GfVec4f(1.0f, 0.0f, 0.0f, 1.0f));
    writeSolidPng(tmp.path / "mask.png", 2, 2, GfVec4f(1.0f, 1.0f, 1.0f, 0.5f));
    writeFile(tmp.path / "values.mtl",
              "newmtl m\n"
              "map_Kd -blendu off color.png\n"
              "map_d -imfchan g mask.png\n");
    writeFile(tmp.path / "values.obj",
              "mtllib values.mtl\n"
              "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
              "vt 0 0\nvt 1 0\nvt 0 1\n"
              "usemtl m\nf 1/1 2/2 3/3\n");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "values.obj").string());
    ASSERT_TRUE(stage);

    UsdData imported;
    ASSERT_TRUE(readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), imported, "import"));
    EXPECT_TRUE(findTexturedBaseColor(imported));
    ASSERT_EQ(imported.openPbrMaterials.size() + imported.materials.size(), 1u);
    const Input& opacity = imported.openPbrMaterials.empty()
                             ? imported.materials[0].opacity
                             : imported.openPbrMaterials[0].geometry_opacity;
    EXPECT_GE(opacity.image, 0);
    ASSERT_LT(opacity.image, static_cast<int>(imported.images.size()));
    EXPECT_EQ(imported.images[opacity.image].uri.find(' '), std::string::npos)
      << imported.images[opacity.image].uri;
    EXPECT_EQ(opacity.channel, AdobeTokens->g);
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

// The scale and bias of a height texture are written as the -mm range of disp.
TEST(OBJSanityTests, WriteMtlDispRange)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeSolidPng(tmp.path / "height.png", 2, 2, GfVec4f(0.5f, 0.5f, 0.5f, 1.0f));
    writeFile(tmp.path / "height.usda", R"(#usda 1.0
def Mesh "mesh" (
    prepend apiSchemas = ["MaterialBindingAPI"]
)
{
    int[] faceVertexCounts = [3]
    int[] faceVertexIndices = [0, 1, 2]
    point3f[] points = [(0, 0, 0), (1, 0, 0), (0, 1, 0)]
    rel material:binding = </m>
}

def Material "m"
{
    token outputs:surface.connect = </m/surface.outputs:surface>

    def Shader "surface"
    {
        uniform token info:id = "UsdPreviewSurface"
        float inputs:displacement.connect = </m/height.outputs:r>
        token outputs:surface
    }

    def Shader "height"
    {
        uniform token info:id = "UsdUVTexture"
        asset inputs:file = @./height.png@
        float4 inputs:scale = (0.25, 0.25, 0.25, 0.25)
        float4 inputs:bias = (-0.125, -0.125, -0.125, -0.125)
        float outputs:r
    }
}
)");
    UsdStageRefPtr stage = UsdStage::Open((tmp.path / "height.usda").string());
    ASSERT_TRUE(stage);
    ASSERT_TRUE(stage->Export((tmp.path / "out.obj").string()));

    std::ifstream file(tmp.path / "out.mtl");
    std::stringstream text;
    text << file.rdbuf();
    EXPECT_NE(text.str().find("disp -mm -0.125 0.25 "), std::string::npos) << text.str();
}

// A single Tr value is the transparency; d wins over it in either order, and a three value Tr is
// the transmission filter written by older versions of the plugin.
TEST(OBJSanityTests, MtlTrIsTransparency)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeFile(tmp.path / "tr.mtl",
              "newmtl onlyTr\n"
              "Tr 0.25\n"
              "newmtl dThenTr\n"
              "d 0.5\n"
              "Tr 0.9\n"
              "newmtl trThenD\n"
              "Tr 0.9\n"
              "d 0.5\n"
              "newmtl legacyTr\n"
              "Tr 0.2 0.4 0.6\n");
    writeFile(tmp.path / "tr.obj",
              "mtllib tr.mtl\n"
              "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
              "usemtl onlyTr\nf 1 2 3\n"
              "usemtl dThenTr\nf 1 2 3\n"
              "usemtl trThenD\nf 1 2 3\n"
              "usemtl legacyTr\nf 1 2 3\n");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "tr.obj").string());
    ASSERT_TRUE(stage);

    UsdData imported;
    ASSERT_TRUE(readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), imported, "import"));
    auto opacityOf = [&](const std::string& name) {
        for (const OpenPbrMaterial& m : imported.openPbrMaterials) {
            if (m.name == name) {
                return m.geometry_opacity.value.GetWithDefault<float>(1.0f);
            }
        }
        for (const Material& m : imported.materials) {
            if (m.name == name) {
                return m.opacity.value.GetWithDefault<float>(1.0f);
            }
        }
        return -1.0f;
    };
    EXPECT_FLOAT_EQ(opacityOf("onlyTr"), 0.75f);
    EXPECT_FLOAT_EQ(opacityOf("dThenTr"), 0.5f);
    EXPECT_FLOAT_EQ(opacityOf("trThenD"), 0.5f);
    EXPECT_FLOAT_EQ(opacityOf("legacyTr"), 1.0f);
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

// The illumination models 0 and 1 have no highlights, so their specular weight is 0.
TEST(OBJSanityTests, MtlIllumWithoutHighlights)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeFile(tmp.path / "illum.mtl",
              "newmtl color\nKd 0.5 0.5 0.5\nillum 0\n"
              "newmtl ambient\nKd 0.5 0.5 0.5\nillum 1\n"
              "newmtl highlight\nKd 0.5 0.5 0.5\nillum 2\n");
    writeFile(tmp.path / "illum.obj",
              "mtllib illum.mtl\n"
              "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
              "usemtl color\nf 1 2 3\n"
              "usemtl ambient\nf 1 2 3\n"
              "usemtl highlight\nf 1 2 3\n");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "illum.obj").string());
    ASSERT_TRUE(stage);

    UsdData imported;
    ASSERT_TRUE(readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), imported, "import"));
    auto specularWeight = [&](const std::string& name) {
        float weight = 1.0f;
        for (const OpenPbrMaterial& m : imported.openPbrMaterials) {
            if (m.name == name && m.specular_weight.value.IsHolding<float>()) {
                weight = m.specular_weight.value.UncheckedGet<float>();
            }
        }
        for (const Material& m : imported.materials) {
            if (m.name == name && m.specularLevel.value.IsHolding<float>()) {
                weight = m.specularLevel.value.UncheckedGet<float>();
            }
        }
        return weight;
    };
    EXPECT_FLOAT_EQ(specularWeight("color"), 0.0f);
    EXPECT_FLOAT_EQ(specularWeight("ambient"), 0.0f);
    EXPECT_FLOAT_EQ(specularWeight("highlight"), 1.0f);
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

// d and Tr multiply map_d, also when they are 1 and 0. Exporters write them next to each map.
TEST(OBJSanityTests, MtlMapDIsScaledByDissolve)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeSolidPng(tmp.path / "mask.png", 2, 2, GfVec4f(0.5f));
    writeFile(tmp.path / "mask.mtl",
              "newmtl d1\nd 1.0\nmap_d mask.png\n"
              "newmtl tr0\nmap_d mask.png\nTr 0.0\n"
              "newmtl d05\nd 0.5\nmap_d mask.png\n");
    writeFile(tmp.path / "mask.obj",
              "mtllib mask.mtl\n"
              "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
              "vt 0 0\nvt 1 0\nvt 0 1\n"
              "usemtl d1\nf 1/1 2/2 3/3\n"
              "usemtl tr0\nf 1/1 2/2 3/3\n"
              "usemtl d05\nf 1/1 2/2 3/3\n");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "mask.obj").string());
    ASSERT_TRUE(stage);

    UsdData imported;
    ASSERT_TRUE(readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), imported, "import"));
    auto expectOpacityMap = [&](const std::string& name, float scale) {
        SCOPED_TRACE(name);
        Input opacity;
        for (const OpenPbrMaterial& m : imported.openPbrMaterials) {
            if (m.name == name) {
                opacity = m.geometry_opacity;
            }
        }
        for (const Material& m : imported.materials) {
            if (m.name == name) {
                opacity = m.opacity;
            }
        }
        EXPECT_GE(opacity.image, 0);
        EXPECT_FLOAT_EQ(opacity.scale[3], scale);
    };
    expectOpacityMap("d1", 1.0f);
    expectOpacityMap("tr0", 1.0f);
    expectOpacityMap("d05", 0.5f);
}

// Maps of single values hold data, so their UsdPreviewSurface readers must not decode sRGB.
TEST(OBJSanityTests, MtlScalarMapsAreRaw)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeSolidPng(tmp.path / "map.png", 2, 2, GfVec4f(0.5f, 0.5f, 0.5f, 0.5f));
    writeFile(tmp.path / "maps.mtl",
              "newmtl m\n"
              "map_Kd map.png\n"
              "map_Pr map.png\n"
              "map_Pm map.png\n"
              "map_d map.png\n"
              "disp map.png\n");
    writeFile(tmp.path / "maps.obj",
              "mtllib maps.mtl\n"
              "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
              "vt 0 0\nvt 1 0\nvt 0 1\n"
              "usemtl m\nf 1/1 2/2 3/3\n");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "maps.obj").string());
    ASSERT_TRUE(stage);

    int scalarMaps = 0;
    for (const UsdPrim& prim : stage->Traverse()) {
        UsdShadeShader shader(prim);
        TfToken id;
        if (!shader || !shader.GetShaderId(&id) || id != "UsdUVTexture") {
            continue;
        }
        TfToken colorSpace;
        if (UsdShadeInput input = shader.GetInput(TfToken("sourceColorSpace"))) {
            input.Get(&colorSpace);
        }
        if (prim.GetName() == "diffuseColor") {
            EXPECT_NE(colorSpace, TfToken("raw"));
        } else {
            EXPECT_EQ(colorSpace, TfToken("raw")) << prim.GetPath();
            scalarMaps++;
        }
    }
    EXPECT_GE(scalarMaps, 3);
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

#ifdef USD_FILEFORMATS_ENABLE_ASM
// Every material network reads Ke unscaled: ASM gets an emissive intensity of 1, and the shared
// emissive material input holds Ke.
TEST(OBJSanityTests, MtlEmissionAsmIntensityIsOne)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeFile(tmp.path / "emissive.mtl", "newmtl light\nKd 0 0 0\nKe 2 2 2\n");
    writeFile(tmp.path / "emissive.obj",
              "mtllib emissive.mtl\nv 0 0 0\nv 1 0 0\nv 0 1 0\nusemtl light\nf 1 2 3\n");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "emissive.obj").string(), "writeASM=true");
    ASSERT_TRUE(stage);

    auto resolve = [](const UsdShadeShader& shader, const char* name, auto* value) {
        UsdShadeInput input = shader.GetInput(TfToken(name));
        ASSERT_TRUE(input) << name;
        for (const UsdAttribute& attr : input.GetValueProducingAttributes()) {
            attr.Get(value);
        }
    };
    size_t asmCount = 0;
    for (const UsdPrim& prim : stage->Traverse()) {
        UsdShadeShader shader(prim);
        TfToken id;
        if (!shader || !shader.GetShaderId(&id)) {
            continue;
        }
        GfVec3f color(0.0f);
        if (id == "AdobeStandardMaterial_4_0") {
            asmCount++;
            float intensity = 0.0f;
            resolve(shader, "emissiveIntensity", &intensity);
            EXPECT_FLOAT_EQ(intensity, 1.0f);
            resolve(shader, "emissive", &color);
            EXPECT_FLOAT_EQ(color[0], 2.0f);
        } else if (id == "ND_open_pbr_surface_surfaceshader") {
            resolve(shader, "emission_color", &color);
            EXPECT_FLOAT_EQ(color[0], 2.0f);
        }
    }
    EXPECT_EQ(asmCount, 1u);
}
#endif // USD_FILEFORMATS_ENABLE_ASM

// A black Kd is written as the base color instead of leaving the surface shader's default.
TEST(OBJSanityTests, MtlBlackDiffuse)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeFile(tmp.path / "black.mtl",
              "newmtl black\nKd 0 0 0\nKe 1 1 1\n"
              "newmtl unset\nKe 1 1 1\n");
    writeFile(tmp.path / "black.obj",
              "mtllib black.mtl\n"
              "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
              "usemtl black\nf 1 2 3\n"
              "usemtl unset\nf 1 2 3\n");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "black.obj").string());
    ASSERT_TRUE(stage);

    UsdData imported;
    ASSERT_TRUE(readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), imported, "import"));
    auto baseColor = [&](const std::string& name) {
        for (const OpenPbrMaterial& m : imported.openPbrMaterials) {
            if (m.name == name) {
                return m.base_color.value;
            }
        }
        for (const Material& m : imported.materials) {
            if (m.name == name) {
                return m.diffuseColor.value;
            }
        }
        return VtValue();
    };
    EXPECT_EQ(baseColor("black"), VtValue(GfVec3f(0.0f)));
    EXPECT_TRUE(baseColor("unset").IsEmpty());
}

// The -clamp option sets the wrap modes of a map, and of the maps baked from it.
TEST(OBJSanityTests, MtlClampSetsWrapModes)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeSolidPng(tmp.path / "map.png", 2, 2, GfVec4f(0.5f, 0.5f, 0.5f, 1.0f));
    for (const auto& [name, clamped] :
         { std::pair("repeated", false), std::pair("clamped", true) }) {
        const std::string option = clamped ? "-clamp on " : "";
        writeFile(tmp.path / (std::string(name) + ".mtl"),
                  "newmtl m\nmap_Kd " + option + "map.png\nmap_Ns " + option + "map.png\nbump " +
                    option + "map.png\n");
        writeFile(tmp.path / (std::string(name) + ".obj"),
                  std::string("mtllib ") + name +
                    ".mtl\n"
                    "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
                    "vt 0 0\nvt 1 0\nvt 0 1\n"
                    "usemtl m\nf 1/1 2/2 3/3\n");
        UsdStageRefPtr stage = openAssetStage((tmp.path / (std::string(name) + ".obj")).string());
        ASSERT_TRUE(stage) << name;

        UsdData imported;
        ASSERT_TRUE(readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), imported, "import"));
        std::vector<Input> maps;
        for (const OpenPbrMaterial& m : imported.openPbrMaterials) {
            maps = { m.base_color, m.specular_roughness, m.geometry_normal };
        }
        for (const Material& m : imported.materials) {
            maps = { m.diffuseColor, m.roughness, m.normal };
        }
        ASSERT_EQ(maps.size(), 3u) << name;
        for (const Input& map : maps) {
            EXPECT_GE(map.image, 0) << name;
            EXPECT_EQ(map.wrapS == AdobeTokens->clamp, clamped) << name;
            EXPECT_EQ(map.wrapT == AdobeTokens->clamp, clamped) << name;
        }
    }
}

// The -bm option scales the slope of a normal map.
TEST(OBJSanityTests, MtlNormalMapMultiplier)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeSolidPng(tmp.path / "normal.png", 2, 2, GfVec4f(0.5f, 0.5f, 1.0f, 1.0f));
    writeFile(tmp.path / "norm.mtl",
              "newmtl plain\nnorm normal.png\n"
              "newmtl scaled\nnorm -bm 0.25 normal.png\n");
    writeFile(tmp.path / "norm.obj",
              "mtllib norm.mtl\n"
              "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
              "vt 0 0\nvt 1 0\nvt 0 1\n"
              "usemtl plain\nf 1/1 2/2 3/3\n"
              "usemtl scaled\nf 1/1 2/2 3/3\n");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "norm.obj").string());
    ASSERT_TRUE(stage);

    int readers = 0;
    for (const UsdPrim& prim : stage->Traverse()) {
        UsdShadeShader shader(prim);
        TfToken id;
        if (!shader || !shader.GetShaderId(&id) || id != "UsdUVTexture") {
            continue;
        }
        GfVec4f scale(0.0f), bias(0.0f);
        prim.GetAttribute(TfToken("inputs:scale")).Get(&scale);
        prim.GetAttribute(TfToken("inputs:bias")).Get(&bias);
        const bool scaled = prim.GetPath().GetString().find("/scaled/") != std::string::npos;
        const float slope = scaled ? 0.25f : 1.0f;
        EXPECT_EQ(scale, GfVec4f(2.0f * slope, 2.0f * slope, 2.0f, 1.0f)) << prim.GetPath();
        EXPECT_EQ(bias, GfVec4f(-slope, -slope, -1.0f, 0.0f)) << prim.GetPath();
        readers++;
    }
    EXPECT_EQ(readers, 2);
}

// The disp map becomes the displacement of the material, scaled and offset by -mm.
TEST(OBJSanityTests, MtlDispIsDisplacement)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeSolidPng(tmp.path / "height.png", 2, 2, GfVec4f(0.5f, 0.5f, 0.5f, 1.0f));
    writeFile(tmp.path / "disp.mtl",
              "newmtl flat\nKd 0.8 0.8 0.8\n"
              "newmtl displaced\nKd 0.8 0.8 0.8\ndisp -mm 0.1 0.3 height.png\n");
    writeFile(tmp.path / "disp.obj",
              "mtllib disp.mtl\n"
              "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
              "vt 0 0\nvt 1 0\nvt 0 1\n"
              "usemtl flat\nf 1/1 2/2 3/3\n"
              "usemtl displaced\nf 1/1 2/2 3/3\n");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "disp.obj").string());
    ASSERT_TRUE(stage);

    UsdData imported;
    ASSERT_TRUE(readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), imported, "import"));
    auto displacement = [&](const std::string& name) {
        for (const OpenPbrMaterial& m : imported.openPbrMaterials) {
            if (m.name == name) {
                return m.displacement;
            }
        }
        for (const Material& m : imported.materials) {
            if (m.name == name) {
                return m.displacement;
            }
        }
        return Input();
    };
    EXPECT_TRUE(displacement("flat").isEmpty());
    const Input height = displacement("displaced");
    EXPECT_GE(height.image, 0);
    EXPECT_FLOAT_EQ(height.scale[0], 0.3f);
    EXPECT_FLOAT_EQ(height.bias[0], 0.1f);
}

// A Ks, Ns or Pr of zero is a value: it does not fall back to the default of the Phong conversion
// or of the surface shader.
TEST(OBJSanityTests, MtlZeroSpecularAndRoughnessAreKept)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeFile(tmp.path / "zero.mtl",
              "newmtl noSpecular\nKd 1 1 1\nKs 0 0 0\nNs 200\n"
              "newmtl noShininess\nKd 1 1 1\nKs 1 1 1\nNs 0\n"
              "newmtl smooth\nKd 1 1 1\nPr 0\n");
    writeFile(tmp.path / "zero.obj",
              "mtllib zero.mtl\n"
              "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
              "usemtl noSpecular\nf 1 2 3\n"
              "usemtl noShininess\nf 1 2 3\n"
              "usemtl smooth\nf 1 2 3\n");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "zero.obj").string());
    ASSERT_TRUE(stage);

    for (const auto& [name, expected] : { std::pair("noSpecular", 1.0f),
                                          std::pair("noShininess", 1.0f),
                                          std::pair("smooth", 0.0f) }) {
        float roughness = -1.0f;
        const UsdPrim material =
          stage->GetPrimAtPath(SdfPath(std::string("/zero/Materials/") + name));
        ASSERT_TRUE(material) << name;
        const UsdAttribute attr = material.GetAttribute(TfToken("inputs:specularRoughness"));
        ASSERT_TRUE(attr && attr.Get(&roughness)) << name;
        EXPECT_NEAR(roughness, expected, 1e-6f) << name;
    }
}
