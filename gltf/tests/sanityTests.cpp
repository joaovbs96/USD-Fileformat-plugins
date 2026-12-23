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
#include <fileformatutils/common.h>
#include <fileformatutils/featureFlags.h>
#include <fileformatutils/images.h>
#include <fileformatutils/layerRead.h>
#include <fileformatutils/materials.h>
#include <fileformatutils/pathUtils.h>
#include <fileformatutils/test.h>
#include <gtest/gtest.h>
#include <pxr/base/gf/math.h>
#include <pxr/base/gf/matrix4d.h>
#include <pxr/base/gf/quatd.h>
#include <pxr/base/gf/range3f.h>
#include <pxr/base/gf/vec3d.h>
#include <pxr/base/gf/vec3f.h>
#include <pxr/base/gf/vec4d.h>
#include <pxr/base/tf/pathUtils.h>
#include <pxr/usd/ar/asset.h>
#include <pxr/usd/ar/packageUtils.h>
#include <pxr/usd/ar/resolver.h>
#include <pxr/usd/sdf/assetPath.h>
#include <pxr/usd/usd/attribute.h>
#include <pxr/usd/usd/prim.h>
#include <pxr/usd/usd/primRange.h>
#include <pxr/usd/usd/stage.h>
#include <pxr/usd/usdGeom/basisCurves.h>
#include <pxr/usd/usd/variantSets.h>
#include <pxr/usd/usdGeom/mesh.h>
#include <pxr/usd/usdGeom/points.h>
#include <pxr/usd/usdGeom/primvarsAPI.h>
#include <pxr/usd/usdGeom/xformable.h>
#include <pxr/usd/usdShade/input.h>
#include <pxr/usd/usdShade/material.h>
#include <pxr/usd/usdShade/materialBindingAPI.h>
#include <pxr/usd/usdShade/shader.h>
#include <pxr/usd/usdSkel/cache.h>
#include <pxr/usd/usdSkel/root.h>
#include <pxr/usd/usdSkel/skeletonQuery.h>
#include <pxr/usd/usdSkel/skinningQuery.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <set>
#include <sstream>

#include <nlohmann/json.hpp>

PXR_NAMESPACE_USING_DIRECTIVE

// Returns the OpenPBR surface shader prim for a material at the given path, or an invalid prim
// if the material does not exist or was not written as OpenPBR (e.g. legacy mode).
// The OpenPBR writer nests shaders under a NodeGraph named "OpenPBR" inside the material,
// and the surface shader itself is also named "OpenPBR": <materialPath>/OpenPBR/OpenPBR
static UsdPrim
getOpenPbrSurfacePrim(UsdStageRefPtr stage, const std::string& materialPath)
{
    return stage->GetPrimAtPath(SdfPath(materialPath + "/OpenPBR/OpenPBR"));
}

// Reads the resolved value of an OpenPBR surface shader input.
// Uses UsdShadeShader / UsdShadeInput so that:
//   - connections are correctly prioritised over local values (UsdShade semantics), and
//   - multi-hop connection chains are fully traversed via GetValueProducingAttribute().
template<typename T>
static bool
getShaderInput(const UsdPrim& shaderPrim, const char* name, T* out)
{
    UsdShadeInput input = UsdShadeShader(shaderPrim).GetInput(TfToken(name));
    if (!input)
        return false;
    UsdShadeAttributeVector valueAttrs =
      input.GetValueProducingAttributes(/*shaderOutputsOnly=*/false);
    for (const UsdAttribute& attr : valueAttrs) {
        if (attr.Get(out))
            return true;
    }
    return false;
}

TEST(GlTFSanityTests, LoadCube)
{
    // Load a GLTF
    UsdStageRefPtr stage = openAssetStage(assetDir + "SanityCube.gltf");
    ASSERT_TRUE(stage);
    UsdPrim mesh = stage->GetPrimAtPath(SdfPath("/SanityCube/Cube"));
    ASSERT_TRUE(mesh);
}

// A KHR_lights_punctual light without a color is white, as the extension specifies. An authored
// color is kept.
TEST(GlTFSanityTests, ImportLightDefaultColor)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    const std::filesystem::path gltfPath = tmp.path / "lights.gltf";
    writeFile(gltfPath, R"({
  "asset": { "version": "2.0" },
  "extensionsUsed": [ "KHR_lights_punctual" ],
  "extensions": { "KHR_lights_punctual": { "lights": [
    { "name": "Default", "type": "point", "intensity": 10 },
    { "name": "Red", "type": "point", "intensity": 10, "color": [ 1, 0, 0 ] }
  ] } },
  "scene": 0,
  "scenes": [ { "nodes": [ 0, 1 ] } ],
  "nodes": [
    { "extensions": { "KHR_lights_punctual": { "light": 0 } } },
    { "extensions": { "KHR_lights_punctual": { "light": 1 } } }
  ]
})");
    UsdStageRefPtr stage = openAssetStage(gltfPath.string());
    ASSERT_TRUE(stage);

    std::vector<GfVec3f> colors;
    for (const UsdPrim& prim : stage->Traverse()) {
        if (UsdAttribute color = prim.GetAttribute(TfToken("inputs:color"))) {
            GfVec3f value;
            ASSERT_TRUE(color.Get(&value));
            colors.push_back(value);
        }
    }
    ASSERT_EQ(colors.size(), 2u);
    EXPECT_EQ(std::count(colors.begin(), colors.end(), GfVec3f(1.0f, 1.0f, 1.0f)), 1);
    EXPECT_EQ(std::count(colors.begin(), colors.end(), GfVec3f(1.0f, 0.0f, 0.0f)), 1);
}

// glTF import must author an extent on each mesh so downstream UsdGeomBBoxCache queries are
// O(1) rather than re-deriving bounds from every vertex. The authored extent must equal the
// bounds of the mesh points.
TEST(GlTFSanityTests, ImportAuthorsMeshExtent)
{
    UsdStageRefPtr stage = openAssetStage(assetDir + "SanityCube.gltf");
    ASSERT_TRUE(stage);

    // The mesh is nested under the node hierarchy, not at a fixed path, so find it by type.
    UsdGeomMesh mesh;
    for (const UsdPrim& prim : stage->Traverse()) {
        if (prim.IsA<UsdGeomMesh>()) {
            mesh = UsdGeomMesh(prim);
            break;
        }
    }
    ASSERT_TRUE(mesh) << "no UsdGeomMesh found in imported glTF";

    UsdAttribute extentAttr = mesh.GetExtentAttr();
    ASSERT_TRUE(extentAttr.IsAuthored()) << "glTF-imported mesh has no authored extent";

    VtVec3fArray extent;
    ASSERT_TRUE(extentAttr.Get(&extent));
    ASSERT_EQ(extent.size(), 2u);

    VtVec3fArray points;
    ASSERT_TRUE(mesh.GetPointsAttr().Get(&points));
    ASSERT_FALSE(points.empty());

    GfRange3f expected;
    for (const GfVec3f& pt : points) {
        expected.UnionWith(pt);
    }
    EXPECT_EQ(extent[0], expected.GetMin());
    EXPECT_EQ(extent[1], expected.GetMax());
}

// Each imported Camera prim records the index of its glTF camera in customData, including when
// several nodes use the same camera.
TEST(GlTFSanityTests, ImportCameraIndexCustomData)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    const std::filesystem::path gltfPath = tmp.path / "cameras.gltf";
    writeFile(gltfPath, R"({
  "asset": { "version": "2.0" },
  "scene": 0,
  "scenes": [ { "nodes": [ 0, 1, 2 ] } ],
  "nodes": [
    { "name": "Front", "camera": 1 },
    { "name": "Side", "camera": 0 },
    { "name": "Back", "camera": 1, "translation": [ 0, 0, -5 ] }
  ],
  "cameras": [
    { "type": "perspective", "perspective": { "yfov": 0.8, "znear": 0.1, "zfar": 100 } },
    { "type": "orthographic",
      "orthographic": { "xmag": 1, "ymag": 1, "znear": 0.1, "zfar": 100 } }
  ]
})");
    UsdStageRefPtr stage = openAssetStage(gltfPath.string());
    ASSERT_TRUE(stage);

    std::map<std::string, int> indices;
    for (const UsdPrim& prim : stage->Traverse()) {
        if (prim.GetTypeName() == TfToken("Camera")) {
            const VtValue index = prim.GetCustomDataByKey(TfToken("gltf:cameraIndex"));
            ASSERT_TRUE(index.IsHolding<int>()) << prim.GetPath().GetString();
            indices[prim.GetParent().GetName()] = index.UncheckedGet<int>();
        }
    }
    ASSERT_EQ(indices.size(), 3u);
    EXPECT_EQ(indices["Front"], 1);
    EXPECT_EQ(indices["Side"], 0);
    EXPECT_EQ(indices["Back"], 1);
}

// When the file names its default scene, only that scene is imported. Without one, every scene is.
TEST(GlTFSanityTests, ImportDefaultSceneOnly)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    auto importedNodes = [&](const std::string& fileName, const std::string& sceneProperty) {
        const std::string gltf = R"({
            "asset": { "version": "2.0" },
            "nodes": [ { "name": "First" }, { "name": "Second" } ],
            "scenes": [ { "nodes": [ 0 ] }, { "nodes": [ 1 ] } ])" +
                                 sceneProperty + "}";
        const std::filesystem::path path = tmp.path / fileName;
        writeFile(path, gltf);
        std::set<std::string> names;
        UsdStageRefPtr stage = openAssetStage(path.string());
        if (stage) {
            for (const UsdPrim& prim : stage->Traverse()) {
                names.insert(prim.GetName().GetString());
            }
        }
        return names;
    };
    const std::set<std::string> defaultScene = importedNodes("default.gltf", R"(, "scene": 1)");
    EXPECT_EQ(defaultScene.count("First"), 0u);
    EXPECT_EQ(defaultScene.count("Second"), 1u);
    const std::set<std::string> allScenes = importedNodes("all.gltf", "");
    EXPECT_EQ(allScenes.count("First"), 1u);
    EXPECT_EQ(allScenes.count("Second"), 1u);
}

// Regression: a Draco-compressed mesh (KHR_draco_mesh_compression) must import with geometry.
// The accessor readers' security hardening centers on accessorDataFitsBufferView(), which only
// applies to buffer-view-backed data. A Draco (or sparse) attribute accessor has no buffer view
// of its own, so treating a failed fit-check as a reason to zero its vertex count silently drops
// all decoder-sourced geometry — the mesh imports as an empty Mesh with no points. That is a
// silent geometry drop, not a crash, so crash checks cannot catch it; this test
// asserts the imported Draco mesh actually has points.
//
// Compiled only where the build actually decodes Draco: gltf/src/CMakeLists.txt publishes the
// USDGLTF_DRACO_DECODE_AVAILABLE property (USD_FILEFORMATS_ENABLE_DRACO ON *and* header-only
// tinygltf, so tinygltf.cpp is built with the decoder), which gltf/tests/CMakeLists.txt turns into
// this compile define. Without a functional decoder the attribute accessors stay unbacked and the
// mesh legitimately imports empty, so the has-geometry assertion only holds where decode is
// available.
#ifdef USDGLTF_DRACO_DECODE_AVAILABLE
TEST(GlTFSanityTests, ImportDracoMeshHasGeometry)
{
    UsdStageRefPtr stage = openAssetStage(assetDir + "DracoCompressedMesh.glb");
    ASSERT_TRUE(stage) << "Draco-compressed glTF failed to open";

    UsdGeomMesh mesh;
    for (const UsdPrim& prim : stage->Traverse()) {
        if (prim.IsA<UsdGeomMesh>()) {
            mesh = UsdGeomMesh(prim);
            break;
        }
    }
    ASSERT_TRUE(mesh) << "no UsdGeomMesh found in imported Draco glTF";

    VtVec3fArray points;
    ASSERT_TRUE(mesh.GetPointsAttr().Get(&points));
    EXPECT_FALSE(points.empty())
      << "Draco mesh imported with no points — decoder-sourced accessors (no buffer view) were "
         "dropped by the buffer-view fit-check";
}
#endif // USDGLTF_DRACO_DECODE_AVAILABLE

// Thin-walled transmission: KHR_materials_transmission with no volume extension.
// The material is thin-walled by default, so base_color should be used as
// transmission_color directly without needing a coat layer.
TEST(GlTFSanityTests, ImportTransmissionThinWalled)
{
    UsdStageRefPtr stage = openAssetStage(assetDir + "TransmissionThinWalled.gltf");
    ASSERT_TRUE(stage);
    ASSERT_TRUE(stage->GetPrimAtPath(SdfPath("/TransmissionThinWalled")))
      << "Root prim missing — scene did not import";
    ASSERT_TRUE(stage->GetPrimAtPath(SdfPath("/TransmissionThinWalled/Cube")))
      << "Cube mesh prim missing";
    ASSERT_TRUE(stage->GetPrimAtPath(SdfPath("/TransmissionThinWalled/Materials")))
      << "Materials scope missing";

    // Material attribute checks require OpenPBR mode.
    UsdPrim shader = getOpenPbrSurfacePrim(
      stage, "/TransmissionThinWalled/Materials/TransmissionThinWalledMaterial");
    if (!shader) {
        GTEST_SKIP() << "OpenPBR surface shader not present — skipping attribute checks "
                        "(non-OpenPBR mode?)";
    }

    // transmission_weight should equal the glTF transmissionFactor (0.9).
    float transmissionWeight = 0.0f;
    ASSERT_TRUE(getShaderInput(shader, "transmission_weight", &transmissionWeight))
      << "transmission_weight input missing or unreadable";
    EXPECT_NEAR(transmissionWeight, 0.9f, 1e-5f);

    // transmission_color should equal base_color (0.8, 0.3, 0.1) — the thin-walled direct path.
    GfVec3f transmissionColor;
    ASSERT_TRUE(getShaderInput(shader, "transmission_color", &transmissionColor))
      << "transmission_color input missing or unreadable";
    EXPECT_EQ(transmissionColor, GfVec3f(0.8f, 0.3f, 0.1f))
      << "transmission_color should equal base_color for thin-walled transmission";

    // No coat layer should have been created — thin-walled takes the direct path.
    float coatWeight = 0.0f;
    if (getShaderInput(shader, "coat_weight", &coatWeight)) {
        EXPECT_EQ(coatWeight, 0.0f) << "coat_weight should be 0 for thin-walled transmission";
    }
}

// Volumetric transmission: KHR_materials_transmission + KHR_materials_volume with
// attenuationDistance > 0 but white attenuation color. There is no effective attenuation,
// so OpenPBR uses zero transmission depth and direct surface tint instead of a coat.
TEST(GlTFSanityTests, ImportTransmissionVolumetric)
{
    UsdStageRefPtr stage = openAssetStage(assetDir + "TransmissionVolumetric.gltf");
    ASSERT_TRUE(stage);
    ASSERT_TRUE(stage->GetPrimAtPath(SdfPath("/TransmissionVolumetric")))
      << "Root prim missing — scene did not import";
    ASSERT_TRUE(stage->GetPrimAtPath(SdfPath("/TransmissionVolumetric/Cube")))
      << "Cube mesh prim missing";
    ASSERT_TRUE(stage->GetPrimAtPath(SdfPath("/TransmissionVolumetric/Materials")))
      << "Materials scope missing";

    // Material attribute checks require OpenPBR mode.
    UsdPrim shader = getOpenPbrSurfacePrim(
      stage, "/TransmissionVolumetric/Materials/TransmissionVolumetricMaterial");
    if (!shader) {
        GTEST_SKIP() << "OpenPBR surface shader not present — skipping attribute checks "
                        "(non-OpenPBR mode?)";
    }

    float depth = -1.0f;
    ASSERT_TRUE(getShaderInput(shader, "transmission_depth", &depth));
    EXPECT_EQ(depth, 0.0f);

    GfVec3f transmissionColor;
    ASSERT_TRUE(getShaderInput(shader, "transmission_color", &transmissionColor));
    EXPECT_EQ(transmissionColor, GfVec3f(0.8f, 0.3f, 0.1f));

    float coatWeight = 0.0f;
    if (getShaderInput(shader, "coat_weight", &coatWeight)) {
        EXPECT_EQ(coatWeight, 0.0f);
    }
}

// KHR_mesh_quantization: integer positions, normalized integer texture coordinates and normalized
// signed normals. A signed normalized value c decodes to max(c / 127, -1) for bytes.
TEST(GlTFSanityTests, ImportMeshQuantization)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    // A 4 x 2 quad: SHORT positions (stride 8), normalized UNSIGNED_SHORT texture coordinates,
    // normalized BYTE normals (0, 0, -127) (stride 4) and UNSIGNED_SHORT indices.
    const std::filesystem::path gltfPath = tmp.path / "quantized.gltf";
    writeFile(gltfPath, R"({
  "asset": { "version": "2.0" },
  "extensionsUsed": [ "KHR_mesh_quantization" ],
  "extensionsRequired": [ "KHR_mesh_quantization" ],
  "scene": 0,
  "scenes": [ { "nodes": [ 0 ] } ],
  "nodes": [ { "mesh": 0 } ],
  "meshes": [ { "name": "Quad", "primitives": [
    { "attributes": { "POSITION": 0, "TEXCOORD_0": 1, "NORMAL": 2 }, "indices": 3 } ] } ],
  "buffers": [ { "byteLength": 76, "uri": "data:application/octet-stream;base64,/v///wAAAAACAP//AAAAAAIAAQAAAAAA/v8BAAAAAAAAAP//////////AAAAAAAAAACBAAAAgQAAAIEAAACBAAAAAQACAAAAAgADAA==" } ],
  "bufferViews": [
    { "buffer": 0, "byteOffset": 0, "byteLength": 32, "byteStride": 8 },
    { "buffer": 0, "byteOffset": 32, "byteLength": 16 },
    { "buffer": 0, "byteOffset": 48, "byteLength": 16, "byteStride": 4 },
    { "buffer": 0, "byteOffset": 64, "byteLength": 12 } ],
  "accessors": [
    { "bufferView": 0, "componentType": 5122, "count": 4, "type": "VEC3",
      "min": [ -2, -1, 0 ], "max": [ 2, 1, 0 ] },
    { "bufferView": 1, "componentType": 5123, "normalized": true, "count": 4, "type": "VEC2" },
    { "bufferView": 2, "componentType": 5120, "normalized": true, "count": 4, "type": "VEC3" },
    { "bufferView": 3, "componentType": 5123, "count": 6, "type": "SCALAR" } ]
})");
    UsdStageRefPtr stage = openAssetStage(gltfPath.string());
    ASSERT_TRUE(stage);

    UsdGeomMesh mesh;
    for (const UsdPrim& prim : stage->Traverse()) {
        if (prim.IsA<UsdGeomMesh>()) {
            mesh = UsdGeomMesh(prim);
        }
    }
    ASSERT_TRUE(mesh);
    VtVec3fArray points;
    ASSERT_TRUE(mesh.GetPointsAttr().Get(&points));
    ASSERT_EQ(points.size(), 4u);
    EXPECT_EQ(points[0], GfVec3f(-2.0f, -1.0f, 0.0f));
    EXPECT_EQ(points[2], GfVec3f(2.0f, 1.0f, 0.0f));

    UsdGeomPrimvarsAPI primvars(mesh.GetPrim());
    VtVec3fArray normals;
    ASSERT_TRUE(primvars.GetPrimvar(TfToken("normals")).ComputeFlattened(&normals));
    ASSERT_FALSE(normals.empty());
    for (const GfVec3f& n : normals) {
        EXPECT_EQ(n, GfVec3f(0.0f, 0.0f, -1.0f));
    }
    VtVec2fArray st;
    ASSERT_TRUE(primvars.GetPrimvar(TfToken("st")).ComputeFlattened(&st));
    ASSERT_EQ(st.size(), 4u);
    // V is flipped on import
    EXPECT_EQ(st[0], GfVec2f(0.0f, 0.0f));
    EXPECT_EQ(st[2], GfVec2f(1.0f, 1.0f));
}

// KHR_materials_coat: maps directly to OpenPBR coat_weight, coat_roughness, and coat_ior.
TEST(GlTFSanityTests, ImportExtCoat)
{
    UsdStageRefPtr stage = openAssetStage(assetDir + "ExtCoat.gltf");
    ASSERT_TRUE(stage);
    ASSERT_TRUE(stage->GetPrimAtPath(SdfPath("/ExtCoat/Materials"))) << "Materials scope missing";

    UsdPrim shader = getOpenPbrSurfacePrim(stage, "/ExtCoat/Materials/CoatMaterial");
    if (!shader) {
        GTEST_SKIP() << "OpenPBR surface shader not present (non-OpenPBR mode?)";
    }

    float coatWeight = 0.0f;
    ASSERT_TRUE(getShaderInput(shader, "coat_weight", &coatWeight))
      << "coat_weight missing or unreadable";
    EXPECT_NEAR(coatWeight, 0.7f, 1e-5f);

    float coatRoughness = 0.0f;
    ASSERT_TRUE(getShaderInput(shader, "coat_roughness", &coatRoughness))
      << "coat_roughness missing or unreadable";
    EXPECT_NEAR(coatRoughness, 0.3f, 1e-5f);

    float coatIor = 0.0f;
    ASSERT_TRUE(getShaderInput(shader, "coat_ior", &coatIor)) << "coat_ior missing or unreadable";
    EXPECT_NEAR(coatIor, 1.8f, 1e-5f);
}

// KHR_materials_variants: a `materialVariant` variant set on the root prim selects the material
// variant. The selected `__default__` variant binds the base materials.
TEST(GlTFSanityTests, ImportMaterialVariants)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    const std::filesystem::path gltfPath = tmp.path / "variants.gltf";
    writeFile(gltfPath, R"({
  "asset": { "version": "2.0" },
  "extensionsUsed": [ "KHR_materials_variants" ],
  "extensions": { "KHR_materials_variants": {
    "variants": [ { "name": "green_variant" }, { "name": "blue_variant" } ] } },
  "scene": 0,
  "scenes": [ { "nodes": [ 0, 1 ] } ],
  "nodes": [ { "name": "A", "mesh": 0 }, { "name": "B", "mesh": 1 } ],
  "materials": [ { "name": "red" }, { "name": "green" }, { "name": "blue" }, { "name": "white" } ],
  "meshes": [
    { "primitives": [ { "attributes": { "POSITION": 0 }, "material": 0,
      "extensions": { "KHR_materials_variants": { "mappings": [
        { "material": 1, "variants": [ 0 ] }, { "material": 2, "variants": [ 1 ] } ] } } } ] },
    { "primitives": [ { "attributes": { "POSITION": 0 }, "material": 3,
      "extensions": { "KHR_materials_variants": { "mappings": [
        { "material": 2, "variants": [ 1 ] } ] } } } ] } ],
  "buffers": [ { "byteLength": 36, "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAA" } ],
  "bufferViews": [ { "buffer": 0, "byteOffset": 0, "byteLength": 36 } ],
  "accessors": [ { "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                   "min": [ 0, 0, 0 ], "max": [ 1, 1, 0 ] } ]
})");
    UsdStageRefPtr stage = openAssetStage(gltfPath.string());
    ASSERT_TRUE(stage);
    UsdPrim root = stage->GetDefaultPrim();
    ASSERT_TRUE(root);
    UsdVariantSet variantSet = root.GetVariantSets().GetVariantSet("materialVariant");
    ASSERT_TRUE(variantSet.IsValid());
    EXPECT_EQ(variantSet.GetVariantNames(),
              std::vector<std::string>({ "__default__", "blue_variant", "green_variant" }));
    EXPECT_EQ(variantSet.GetVariantSelection(), "__default__");

    // Returns the names of the materials bound to the meshes of nodes A and B
    auto boundMaterials = [&]() {
        std::vector<std::string> names;
        for (const UsdPrim& prim : stage->Traverse()) {
            if (prim.IsA<UsdGeomMesh>()) {
                UsdShadeMaterial material = UsdShadeMaterialBindingAPI(prim).ComputeBoundMaterial();
                names.push_back(material ? material.GetPrim().GetName().GetString() : "");
            }
        }
        return names;
    };
    EXPECT_EQ(boundMaterials(), std::vector<std::string>({ "red", "white" }));
    ASSERT_TRUE(variantSet.SetVariantSelection("green_variant"));
    EXPECT_EQ(boundMaterials(), std::vector<std::string>({ "green", "white" }));
    ASSERT_TRUE(variantSet.SetVariantSelection("blue_variant"));
    EXPECT_EQ(boundMaterials(), std::vector<std::string>({ "blue", "blue" }));
}

// KHR_materials_diffuse_roughness: maps diffuseRoughnessFactor to base_diffuse_roughness.
TEST(GlTFSanityTests, ImportExtDiffuseRoughness)
{
    UsdStageRefPtr stage = openAssetStage(assetDir + "ExtDiffuseRoughness.gltf");
    ASSERT_TRUE(stage);
    ASSERT_TRUE(stage->GetPrimAtPath(SdfPath("/ExtDiffuseRoughness/Materials")))
      << "Materials scope missing";

    UsdPrim shader =
      getOpenPbrSurfacePrim(stage, "/ExtDiffuseRoughness/Materials/DiffuseRoughnessMaterial");
    if (!shader) {
        GTEST_SKIP() << "OpenPBR surface shader not present (non-OpenPBR mode?)";
    }

    float diffuseRoughness = 0.0f;
    ASSERT_TRUE(getShaderInput(shader, "base_diffuse_roughness", &diffuseRoughness))
      << "base_diffuse_roughness missing or unreadable";
    EXPECT_NEAR(diffuseRoughness, 0.4f, 1e-5f);
}

// A triangle list whose index count is not a multiple of three keeps only its whole triangles
// instead of authoring more face-vertex indices than its face counts describe.
TEST(GlTFSanityTests, ImportDropsTrailingPartialTriangle)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    // Four FLOAT positions and the four UNSIGNED_SHORT indices 0 1 2 3.
    const std::filesystem::path gltfPath = tmp.path / "incomplete.gltf";
    writeFile(gltfPath, R"({
  "asset": { "version": "2.0" },
  "scene": 0,
  "scenes": [ { "nodes": [ 0 ] } ],
  "nodes": [ { "mesh": 0 } ],
  "meshes": [ { "name": "Incomplete",
                "primitives": [ { "attributes": { "POSITION": 0 }, "indices": 1 } ] } ],
  "buffers": [ { "byteLength": 56, "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAACAPwAAgD8AAAAAAAAAAAAAgD8AAAAAAAABAAIAAwA=" } ],
  "bufferViews": [ { "buffer": 0, "byteOffset": 0, "byteLength": 48 },
                   { "buffer": 0, "byteOffset": 48, "byteLength": 8 } ],
  "accessors": [
    { "bufferView": 0, "componentType": 5126, "count": 4, "type": "VEC3",
      "min": [ 0, 0, 0 ], "max": [ 1, 1, 0 ] },
    { "bufferView": 1, "componentType": 5123, "count": 4, "type": "SCALAR" } ]
})");
    UsdStageRefPtr stage = openAssetStage(gltfPath.string());
    ASSERT_TRUE(stage);

    UsdGeomMesh mesh;
    for (const UsdPrim& prim : stage->Traverse()) {
        if (prim.IsA<UsdGeomMesh>()) {
            mesh = UsdGeomMesh(prim);
        }
    }
    ASSERT_TRUE(mesh);
    VtIntArray counts;
    VtIntArray indices;
    ASSERT_TRUE(mesh.GetFaceVertexCountsAttr().Get(&counts));
    ASSERT_TRUE(mesh.GetFaceVertexIndicesAttr().Get(&indices));
    EXPECT_EQ(counts, VtIntArray({ 3 }));
    EXPECT_EQ(indices, VtIntArray({ 0, 1, 2 }));
}

// A triangle with an index past the last vertex is dropped without the other triangles of its
// primitive.
TEST(GlTFSanityTests, ImportDropsOutOfRangeTriangle)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    // Four FLOAT positions and the six UNSIGNED_SHORT indices 0 1 2, 0 2 7.
    const std::filesystem::path gltfPath = tmp.path / "outOfRange.gltf";
    writeFile(gltfPath, R"({
  "asset": { "version": "2.0" },
  "scene": 0,
  "scenes": [ { "nodes": [ 0 ] } ],
  "nodes": [ { "mesh": 0 } ],
  "meshes": [ { "name": "OutOfRange",
                "primitives": [ { "attributes": { "POSITION": 0 }, "indices": 1 } ] } ],
  "buffers": [ { "byteLength": 60, "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAACAPwAAgD8AAAAAAAAAAAAAgD8AAAAAAAABAAIAAAACAAcA" } ],
  "bufferViews": [ { "buffer": 0, "byteOffset": 0, "byteLength": 48 },
                   { "buffer": 0, "byteOffset": 48, "byteLength": 12 } ],
  "accessors": [
    { "bufferView": 0, "componentType": 5126, "count": 4, "type": "VEC3",
      "min": [ 0, 0, 0 ], "max": [ 1, 1, 0 ] },
    { "bufferView": 1, "componentType": 5123, "count": 6, "type": "SCALAR" } ]
})");
    UsdStageRefPtr stage = openAssetStage(gltfPath.string());
    ASSERT_TRUE(stage);

    UsdGeomMesh mesh;
    for (const UsdPrim& prim : stage->Traverse()) {
        if (prim.IsA<UsdGeomMesh>()) {
            mesh = UsdGeomMesh(prim);
        }
    }
    ASSERT_TRUE(mesh);
    VtVec3fArray points;
    VtIntArray counts;
    VtIntArray indices;
    ASSERT_TRUE(mesh.GetPointsAttr().Get(&points));
    ASSERT_TRUE(mesh.GetFaceVertexCountsAttr().Get(&counts));
    ASSERT_TRUE(mesh.GetFaceVertexIndicesAttr().Get(&indices));
    EXPECT_EQ(points.size(), 4u);
    EXPECT_EQ(counts, VtIntArray({ 3 }));
    EXPECT_EQ(indices, VtIntArray({ 0, 1, 2 }));
}

// KHR_materials_dispersion: maps dispersion to transmission_dispersion_scale and also sets
// transmission_dispersion_abbe_number to the hardcoded value 20.0.
TEST(GlTFSanityTests, ImportExtDispersion)
{
    UsdStageRefPtr stage = openAssetStage(assetDir + "ExtDispersion.gltf");
    ASSERT_TRUE(stage);
    ASSERT_TRUE(stage->GetPrimAtPath(SdfPath("/ExtDispersion/Materials")))
      << "Materials scope missing";

    UsdPrim shader = getOpenPbrSurfacePrim(stage, "/ExtDispersion/Materials/DispersionMaterial");
    if (!shader) {
        GTEST_SKIP() << "OpenPBR surface shader not present (non-OpenPBR mode?)";
    }

    float dispersionScale = 0.0f;
    ASSERT_TRUE(getShaderInput(shader, "transmission_dispersion_scale", &dispersionScale))
      << "transmission_dispersion_scale missing or unreadable";
    EXPECT_NEAR(dispersionScale, 0.05f, 1e-5f);

    float abbeNumber = 0.0f;
    ASSERT_TRUE(getShaderInput(shader, "transmission_dispersion_abbe_number", &abbeNumber))
      << "transmission_dispersion_abbe_number missing or unreadable";
    EXPECT_NEAR(abbeNumber, 20.0f, 1e-5f);
}

// Point primitives are imported as UsdGeomPoints and line primitives as linear
// UsdGeomBasisCurves, with one curve per segment (LINES), one open curve (LINE_STRIP), or one
// curve that returns to its first point (LINE_LOOP). Indexed vertices are expanded. The widths are
// a thousandth of the primitive's size.
TEST(GlTFSanityTests, ImportPointsAndLinesAsPointsAndCurves)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    // Three FLOAT positions shared by all primitives; the LINES primitive has indices 0 1.
    const std::filesystem::path gltfPath = tmp.path / "lines.gltf";
    writeFile(gltfPath, R"({
  "asset": { "version": "2.0" },
  "scene": 0,
  "scenes": [ { "nodes": [ 0, 1, 2, 3 ] } ],
  "nodes": [ { "mesh": 0 }, { "mesh": 1 }, { "mesh": 2 }, { "mesh": 3 } ],
  "meshes": [
    { "name": "Points", "primitives": [ { "attributes": { "POSITION": 0 }, "mode": 0 } ] },
    { "name": "Lines",
      "primitives": [ { "attributes": { "POSITION": 0 }, "indices": 1, "mode": 1 } ] },
    { "name": "Strip", "primitives": [ { "attributes": { "POSITION": 0 }, "mode": 3 } ] },
    { "name": "Loop", "primitives": [ { "attributes": { "POSITION": 0 }, "mode": 2 } ] } ],
  "buffers": [ { "byteLength": 40, "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAAABAA==" } ],
  "bufferViews": [ { "buffer": 0, "byteOffset": 0, "byteLength": 36 },
                   { "buffer": 0, "byteOffset": 36, "byteLength": 4 } ],
  "accessors": [
    { "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
      "min": [ 0, 0, 0 ], "max": [ 1, 1, 0 ] },
    { "bufferView": 1, "componentType": 5123, "count": 2, "type": "SCALAR" } ]
})");
    UsdStageRefPtr stage = openAssetStage(gltfPath.string());
    ASSERT_TRUE(stage);

    int meshes = 0;
    int pointClouds = 0;
    std::map<std::string, VtIntArray> curveCounts;
    std::map<std::string, VtVec3fArray> curvePoints;
    auto checkWidths = [](const UsdAttribute& attribute, const VtVec3fArray& points) {
        GfRange3f bounds;
        for (const GfVec3f& point : points) {
            bounds.UnionWith(point);
        }
        VtFloatArray widths;
        ASSERT_TRUE(attribute.Get(&widths));
        ASSERT_EQ(widths.size(), points.size());
        for (float width : widths) {
            EXPECT_FLOAT_EQ(width, bounds.GetSize().GetLength() / 1000.0f);
        }
    };
    for (const UsdPrim& prim : stage->Traverse()) {
        if (prim.IsA<UsdGeomMesh>()) {
            meshes++;
        } else if (prim.IsA<UsdGeomPoints>()) {
            pointClouds++;
            VtVec3fArray points;
            UsdGeomPoints(prim).GetPointsAttr().Get(&points);
            EXPECT_EQ(points.size(), 3u);
            checkWidths(UsdGeomPoints(prim).GetWidthsAttr(), points);
        } else if (prim.IsA<UsdGeomBasisCurves>()) {
            UsdGeomBasisCurves curves(prim);
            TfToken type;
            curves.GetTypeAttr().Get(&type);
            EXPECT_EQ(type, UsdGeomTokens->linear);
            const std::string name = prim.GetName();
            curves.GetCurveVertexCountsAttr().Get(&curveCounts[name]);
            curves.GetPointsAttr().Get(&curvePoints[name]);
            checkWidths(curves.GetWidthsAttr(), curvePoints[name]);
        }
    }
    EXPECT_EQ(meshes, 0);
    EXPECT_EQ(pointClouds, 1);
    ASSERT_EQ(curveCounts.size(), 3u);
    const VtVec3fArray& lines = curvePoints.begin()->second;
    EXPECT_EQ(curveCounts.begin()->second, VtIntArray({ 2 }));
    ASSERT_EQ(lines.size(), 2u);
    EXPECT_EQ(lines[1], GfVec3f(1.0f, 0.0f, 0.0f));
    const VtVec3fArray& loop = std::next(curvePoints.begin())->second;
    EXPECT_EQ(std::next(curveCounts.begin())->second, VtIntArray({ 4 }));
    ASSERT_EQ(loop.size(), 4u);
    EXPECT_EQ(loop[3], loop[0]);
    EXPECT_EQ(curveCounts.rbegin()->second, VtIntArray({ 3 }));
}

// KHR_materials_fuzz: maps fuzzFactor, fuzzColorFactor, and fuzzRoughnessFactor to the
// OpenPBR fuzz lobe (fuzz_weight, fuzz_color, fuzz_roughness).
TEST(GlTFSanityTests, ImportExtFuzz)
{
    UsdStageRefPtr stage = openAssetStage(assetDir + "ExtFuzz.gltf");
    ASSERT_TRUE(stage);
    ASSERT_TRUE(stage->GetPrimAtPath(SdfPath("/ExtFuzz/Materials"))) << "Materials scope missing";

    UsdPrim shader = getOpenPbrSurfacePrim(stage, "/ExtFuzz/Materials/FuzzMaterial");
    if (!shader) {
        GTEST_SKIP() << "OpenPBR surface shader not present (non-OpenPBR mode?)";
    }

    float fuzzWeight = 0.0f;
    ASSERT_TRUE(getShaderInput(shader, "fuzz_weight", &fuzzWeight))
      << "fuzz_weight missing or unreadable";
    EXPECT_NEAR(fuzzWeight, 0.8f, 1e-5f);

    GfVec3f fuzzColor;
    ASSERT_TRUE(getShaderInput(shader, "fuzz_color", &fuzzColor))
      << "fuzz_color missing or unreadable";
    EXPECT_EQ(fuzzColor, GfVec3f(0.9f, 0.5f, 0.2f));

    float fuzzRoughness = 0.0f;
    ASSERT_TRUE(getShaderInput(shader, "fuzz_roughness", &fuzzRoughness))
      << "fuzz_roughness missing or unreadable";
    EXPECT_NEAR(fuzzRoughness, 0.6f, 1e-5f);
}

// COLOR_0 multiplies the base color, and its alpha multiplies the alpha unless the material is
// opaque. The OpenPBR network multiplies by the displayColor and displayOpacity primvars, which
// default to 1, so a material shared with a primitive without COLOR_0 still renders correctly.
TEST(GlTFSanityTests, ImportVertexColorMultipliesMaterial)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    const float data[] = { 0, 0, 0, 1,    0, 0, 0, 1,    0,               // POSITION
                           1, 0, 0, 0.5f, 0, 1, 0, 0.5f, 0, 0, 1, 0.5f }; // COLOR_0
    writeFile(tmp.path / "vertex_color.bin",
              std::string(reinterpret_cast<const char*>(data), sizeof(data)));
    writeFile(tmp.path / "vertex_color.gltf", R"({
        "asset": { "version": "2.0" },
        "buffers": [ { "uri": "vertex_color.bin", "byteLength": 84 } ],
        "bufferViews": [ { "buffer": 0, "byteLength": 36 },
                         { "buffer": 0, "byteOffset": 36, "byteLength": 48 } ],
        "accessors": [ { "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                         "min": [ 0, 0, 0 ], "max": [ 1, 1, 0 ] },
                       { "bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC4" } ],
        "materials": [ { "name": "Blend", "alphaMode": "BLEND",
                         "pbrMetallicRoughness": { "baseColorFactor": [ 0.5, 0.5, 0.5, 1 ] } },
                       { "name": "Opaque" } ],
        "meshes": [ { "primitives": [
            { "attributes": { "POSITION": 0, "COLOR_0": 1 }, "material": 0 },
            { "attributes": { "POSITION": 0 }, "material": 0 },
            { "attributes": { "POSITION": 0, "COLOR_0": 1 }, "material": 1 } ] } ],
        "nodes": [ { "mesh": 0 } ],
        "scenes": [ { "nodes": [ 0 ] } ],
        "scene": 0
    })");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "vertex_color.gltf").string());
    ASSERT_TRUE(stage);

    UsdPrim blend = getOpenPbrSurfacePrim(stage, "/vertex_color/Materials/Blend");
    UsdPrim opaque = getOpenPbrSurfacePrim(stage, "/vertex_color/Materials/Opaque");
    if (!blend || !opaque) {
        GTEST_SKIP() << "OpenPBR surface shader not present (non-OpenPBR mode?)";
    }

    // Returns the shader connected to an input, or an invalid shader.
    auto source = [](const UsdShadeShader& shader, const char* name) {
        UsdShadeInput input = shader.GetInput(TfToken(name));
        UsdShadeShader result;
        if (input) {
            for (const UsdShadeConnectionSourceInfo& info : input.GetConnectedSources()) {
                result = UsdShadeShader(info.source.GetPrim());
            }
        }
        return result;
    };
    auto shaderId = [](const UsdShadeShader& shader) {
        TfToken id;
        if (shader) {
            shader.GetShaderId(&id);
        }
        return id.GetString();
    };
    auto expectGeompropMultiply = [&](const UsdShadeShader& surface,
                                      const char* inputName,
                                      const std::string& multiplyId,
                                      const std::string& geompropId,
                                      const std::string& geomprop) {
        SCOPED_TRACE(inputName);
        const UsdShadeShader multiply = source(surface, inputName);
        EXPECT_EQ(shaderId(multiply), multiplyId);
        const UsdShadeShader reader = source(multiply, "in2");
        EXPECT_EQ(shaderId(reader), geompropId);
        std::string name;
        EXPECT_TRUE(getShaderInput(reader.GetPrim(), "geomprop", &name));
        EXPECT_EQ(name, geomprop);
    };
    expectGeompropMultiply(UsdShadeShader(blend),
                           "base_color",
                           "ND_multiply_color3",
                           "ND_geompropvalue_color3",
                           "displayColor");
    expectGeompropMultiply(UsdShadeShader(blend),
                           "geometry_opacity",
                           "ND_multiply_float",
                           "ND_geompropvalue_float",
                           "displayOpacity");
    expectGeompropMultiply(UsdShadeShader(opaque),
                           "base_color",
                           "ND_multiply_color3",
                           "ND_geompropvalue_color3",
                           "displayColor");
    EXPECT_NE(shaderId(source(UsdShadeShader(opaque), "geometry_opacity")), "ND_multiply_float");

    // Reading the material back sees through the multiply to the base color factor
    UsdData imported;
    ASSERT_TRUE(readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), imported, "import"));
    ASSERT_EQ(imported.openPbrMaterials.size(), 2u);
    for (const OpenPbrMaterial& material : imported.openPbrMaterials) {
        if (material.name == "Blend") {
            GfVec3f baseColor;
            ASSERT_TRUE(getInputValue(material.base_color, &baseColor));
            EXPECT_EQ(baseColor, GfVec3f(0.5f));
        }
    }
}

// UsdPreviewSurface cannot multiply, so a constant base color and alpha become the fallbacks of
// readers of the displayColor and displayOpacity primvars, which hold COLOR_0.
TEST(GlTFSanityTests, ImportVertexColorInPreviewSurface)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    const float data[] = { 0, 0, 0, 1,    0, 0, 0, 1,    0,               // POSITION
                           1, 0, 0, 0.5f, 0, 1, 0, 0.5f, 0, 0, 1, 0.5f }; // COLOR_0
    writeFile(tmp.path / "vertex_color.bin",
              std::string(reinterpret_cast<const char*>(data), sizeof(data)));
    writeFile(tmp.path / "vertex_color.gltf", R"({
        "asset": { "version": "2.0" },
        "buffers": [ { "uri": "vertex_color.bin", "byteLength": 84 } ],
        "bufferViews": [ { "buffer": 0, "byteLength": 36 },
                         { "buffer": 0, "byteOffset": 36, "byteLength": 48 } ],
        "accessors": [ { "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                         "min": [ 0, 0, 0 ], "max": [ 1, 1, 0 ] },
                       { "bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC4" } ],
        "materials": [ { "name": "Blend", "alphaMode": "BLEND",
                         "pbrMetallicRoughness": { "baseColorFactor": [ 0.5, 0.5, 0.5, 0.75 ] } },
                       { "name": "Opaque" } ],
        "meshes": [ { "primitives": [
            { "attributes": { "POSITION": 0, "COLOR_0": 1 }, "material": 0 },
            { "attributes": { "POSITION": 0, "COLOR_0": 1 }, "material": 1 } ] } ],
        "nodes": [ { "mesh": 0 } ],
        "scenes": [ { "nodes": [ 0 ] } ],
        "scene": 0
    })");
    const std::string path = (tmp.path / "vertex_color.gltf").string();
    UsdStageRefPtr stage = openAssetStage(path);
    ASSERT_TRUE(stage);
    auto surfaceOf = [&](const char* material) {
        return UsdShadeShader(
          stage->GetPrimAtPath(SdfPath(std::string("/vertex_color/Materials/") + material +
                                       "/UsdPreviewSurface/UsdPreviewSurface")));
    };
    const UsdShadeShader blend = surfaceOf("Blend");
    const UsdShadeShader opaque = surfaceOf("Opaque");
    ASSERT_TRUE(blend);
    ASSERT_TRUE(opaque);

    // Returns the shader connected to an input, or an invalid shader.
    auto source = [](const UsdShadeShader& shader, const char* name) {
        UsdShadeInput input = shader.GetInput(TfToken(name));
        UsdShadeShader result;
        if (input) {
            for (const UsdShadeConnectionSourceInfo& info : input.GetConnectedSources()) {
                result = UsdShadeShader(info.source.GetPrim());
            }
        }
        return result;
    };
    auto expectReader = [&](const UsdShadeShader& surface,
                            const char* inputName,
                            const char* readerId,
                            const std::string& primvar,
                            const VtValue& fallback) {
        SCOPED_TRACE(inputName);
        const UsdShadeShader reader = source(surface, inputName);
        ASSERT_TRUE(reader);
        TfToken id;
        reader.GetShaderId(&id);
        EXPECT_EQ(id, TfToken(readerId));
        std::string varname;
        EXPECT_TRUE(getShaderInput(reader.GetPrim(), "varname", &varname));
        EXPECT_EQ(varname, primvar);
        VtValue value;
        for (const UsdAttribute& attr :
             reader.GetInput(TfToken("fallback")).GetValueProducingAttributes()) {
            attr.Get(&value);
        }
        EXPECT_EQ(value, fallback);
    };
    expectReader(
      blend, "diffuseColor", "UsdPrimvarReader_float3", "displayColor", VtValue(GfVec3f(0.5f)));
    expectReader(blend, "opacity", "UsdPrimvarReader_float", "displayOpacity", VtValue(0.75f));
    expectReader(
      opaque, "diffuseColor", "UsdPrimvarReader_float3", "displayColor", VtValue(GfVec3f(1.0f)));
    EXPECT_FALSE(source(opaque, "opacity"));

    // Reading a UsdPreviewSurface network back sees through the readers to the material values
    UsdStageRefPtr previewStage = openAssetStage(path, "writeOpenPBR=false");
    ASSERT_TRUE(previewStage);
    UsdData imported;
    ASSERT_TRUE(readLayer(ReadLayerOptions{}, *previewStage->GetRootLayer(), imported, "import"));
    bool found = false;
    for (const OpenPbrMaterial& material : imported.openPbrMaterials) {
        if (material.name == "Blend") {
            found = true;
            GfVec3f baseColor;
            float opacity = 0.0f;
            ASSERT_TRUE(getInputValue(material.base_color, &baseColor));
            ASSERT_TRUE(getInputValue(material.geometry_opacity, &opacity));
            EXPECT_EQ(baseColor, GfVec3f(0.5f));
            EXPECT_EQ(opacity, 0.75f);
        }
    }
    EXPECT_TRUE(found);
}

// Primitives without a material use the glTF default material, which is the same as an empty
// material. It doesn't take the name of a glTF material, and it uses COLOR_0 when present.
TEST(GlTFSanityTests, ImportDefaultMaterial)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    const float data[] = { 0, 0, 0, 1,    0, 0, 0, 1,    0,               // POSITION
                           1, 0, 0, 0.5f, 0, 1, 0, 0.5f, 0, 0, 1, 0.5f }; // COLOR_0
    writeFile(tmp.path / "default_material.bin",
              std::string(reinterpret_cast<const char*>(data), sizeof(data)));
    writeFile(tmp.path / "default_material.gltf", R"({
        "asset": { "version": "2.0" },
        "buffers": [ { "uri": "default_material.bin", "byteLength": 84 } ],
        "bufferViews": [ { "buffer": 0, "byteLength": 36 },
                         { "buffer": 0, "byteOffset": 36, "byteLength": 48 } ],
        "accessors": [ { "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                         "min": [ 0, 0, 0 ], "max": [ 1, 1, 0 ] },
                       { "bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC4" } ],
        "materials": [ { "name": "DefaultMaterial" } ],
        "meshes": [ { "primitives": [
            { "attributes": { "POSITION": 0, "COLOR_0": 1 }, "material": 0 },
            { "attributes": { "POSITION": 0, "COLOR_0": 1 } },
            { "attributes": { "POSITION": 0 } } ] } ],
        "nodes": [ { "mesh": 0 } ],
        "scenes": [ { "nodes": [ 0 ] } ],
        "scene": 0
    })");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "default_material.gltf").string());
    ASSERT_TRUE(stage);

    std::map<SdfPath, int> bindings;
    for (const UsdPrim& prim : stage->Traverse()) {
        if (prim.IsA<UsdGeomMesh>()) {
            bindings[UsdShadeMaterialBindingAPI(prim).ComputeBoundMaterial().GetPath()]++;
        }
    }
    ASSERT_EQ(bindings.size(), 2u);
    SdfPath explicitPath, defaultPath;
    for (const auto& [path, count] : bindings) {
        (count == 1 ? explicitPath : defaultPath) = path;
    }
    ASSERT_FALSE(explicitPath.IsEmpty());
    ASSERT_FALSE(defaultPath.IsEmpty());
    EXPECT_EQ(explicitPath.GetName(), "DefaultMaterial");
    EXPECT_EQ(explicitPath.GetParentPath(), defaultPath.GetParentPath());

    UsdPrim explicitSurface = getOpenPbrSurfacePrim(stage, explicitPath.GetString());
    UsdPrim defaultSurface = getOpenPbrSurfacePrim(stage, defaultPath.GetString());
    if (!explicitSurface || !defaultSurface) {
        GTEST_SKIP() << "OpenPBR surface shader not present (non-OpenPBR mode?)";
    }
    std::vector<UsdShadeInput> inputs = UsdShadeShader(explicitSurface).GetInputs();
    EXPECT_EQ(inputs.size(), UsdShadeShader(defaultSurface).GetInputs().size());
    for (const UsdShadeInput& input : inputs) {
        const std::string name = input.GetBaseName().GetString();
        SCOPED_TRACE(name);
        VtValue explicitValue, defaultValue;
        EXPECT_EQ(getShaderInput(explicitSurface, name.c_str(), &explicitValue),
                  getShaderInput(defaultSurface, name.c_str(), &defaultValue));
        EXPECT_EQ(explicitValue, defaultValue);
    }

    // Both base colors are a white factor multiplied by displayColor
    for (const UsdPrim& surface : { explicitSurface, defaultSurface }) {
        UsdShadeInput baseColor = UsdShadeShader(surface).GetInput(TfToken("base_color"));
        ASSERT_TRUE(baseColor);
        UsdShadeSourceInfoVector sources = baseColor.GetConnectedSources();
        ASSERT_EQ(sources.size(), 1u);
        GfVec3f factor(0.0f);
        EXPECT_TRUE(getShaderInput(sources[0].source.GetPrim(), "in1", &factor));
        EXPECT_EQ(factor, GfVec3f(1.0f));
    }
}

// KHR_materials_iridescence: maps to the OpenPBR thin-film lobe.
// iridescenceThicknessMaximum is converted from nanometers to micrometers (×0.001).
TEST(GlTFSanityTests, ImportExtIridescence)
{
    UsdStageRefPtr stage = openAssetStage(assetDir + "ExtIridescence.gltf");
    ASSERT_TRUE(stage);
    ASSERT_TRUE(stage->GetPrimAtPath(SdfPath("/ExtIridescence/Materials")))
      << "Materials scope missing";

    UsdPrim shader = getOpenPbrSurfacePrim(stage, "/ExtIridescence/Materials/IridescenceMaterial");
    if (!shader) {
        GTEST_SKIP() << "OpenPBR surface shader not present (non-OpenPBR mode?)";
    }

    float thinFilmWeight = 0.0f;
    ASSERT_TRUE(getShaderInput(shader, "thin_film_weight", &thinFilmWeight))
      << "thin_film_weight missing or unreadable";
    EXPECT_NEAR(thinFilmWeight, 0.75f, 1e-5f);

    float thinFilmIor = 0.0f;
    ASSERT_TRUE(getShaderInput(shader, "thin_film_ior", &thinFilmIor))
      << "thin_film_ior missing or unreadable";
    EXPECT_NEAR(thinFilmIor, 1.5f, 1e-5f);

    // 500 nm × 0.001 = 0.5 μm
    float thinFilmThickness = 0.0f;
    ASSERT_TRUE(getShaderInput(shader, "thin_film_thickness", &thinFilmThickness))
      << "thin_film_thickness missing or unreadable";
    EXPECT_NEAR(thinFilmThickness, 0.5f, 1e-5f)
      << "thin_film_thickness should be iridescenceThicknessMaximum (500 nm) × 0.001 = 0.5 μm";
}

// Helper: read an exported .gltf file back as a string.
static std::string
readExportedGltf(const std::string& path)
{
    std::ifstream f(path);
    if (!f.is_open())
        return {};
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// Helper: parse an exported .gltf file as JSON.  Returns a null JSON value on failure.
static nlohmann::json
parseExportedGltf(const std::string& path)
{
    std::ifstream f(path);
    if (!f.is_open())
        return nullptr;
    try {
        return nlohmann::json::parse(f);
    } catch (const nlohmann::json::parse_error&) {
        return nullptr;
    }
}

// glTF xmag and ymag are half the width and height of an orthographic view, while the USD
// apertures are the full extent in tenths of a scene unit. Export must restore the glTF values.
TEST(GlTFSanityTests, OrthographicCameraSize)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    const std::filesystem::path gltfPath = tmp.path / "ortho.gltf";
    writeFile(gltfPath, R"({
  "asset": { "version": "2.0" },
  "scene": 0,
  "scenes": [ { "nodes": [ 0 ] } ],
  "nodes": [ { "name": "View", "camera": 0 } ],
  "cameras": [ { "type": "orthographic",
                 "orthographic": { "xmag": 3, "ymag": 2, "znear": 0.1, "zfar": 100 } } ]
})");
    UsdStageRefPtr stage = openAssetStage(gltfPath.string());
    ASSERT_TRUE(stage);

    UsdPrim camera;
    for (const UsdPrim& prim : stage->Traverse()) {
        if (prim.GetTypeName() == TfToken("Camera")) {
            camera = prim;
        }
    }
    ASSERT_TRUE(camera);
    float horizontalAperture = 0.0f;
    float verticalAperture = 0.0f;
    ASSERT_TRUE(camera.GetAttribute(TfToken("horizontalAperture")).Get(&horizontalAperture));
    ASSERT_TRUE(camera.GetAttribute(TfToken("verticalAperture")).Get(&verticalAperture));
    EXPECT_NEAR(horizontalAperture, 60.0f, 1e-4f);
    EXPECT_NEAR(verticalAperture, 40.0f, 1e-4f);

    const std::filesystem::path outPath = tmp.path / "exported.gltf";
    ASSERT_TRUE(stage->Export(outPath.string()));
    const nlohmann::json gltf = parseExportedGltf(outPath.string());
    ASSERT_FALSE(gltf.is_null());
    const nlohmann::json& ortho = gltf.at("cameras").at(0).at("orthographic");
    EXPECT_NEAR(ortho.at("xmag").get<float>(), 3.0f, 1e-5f);
    EXPECT_NEAR(ortho.at("ymag").get<float>(), 2.0f, 1e-5f);
}

// A glTF camera ignores the scale of its node and of the node's parents, including when nodes share
// the camera.
TEST(GlTFSanityTests, CameraIgnoresNodeScale)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    const std::filesystem::path gltfPath = tmp.path / "scaled_cameras.gltf";
    writeFile(gltfPath, R"({
  "asset": { "version": "2.0" },
  "scene": 0,
  "scenes": [ { "nodes": [ 0, 1, 2, 3 ] } ],
  "nodes": [
    { "name": "Plain", "camera": 0, "translation": [ 0, 0, 5 ] },
    { "name": "Scaled", "camera": 0, "translation": [ 0, 0, 5 ], "scale": [ 2, 3, 4 ],
      "rotation": [ 0, 0.6, 0, 0.8 ] },
    { "name": "Mirrored", "camera": 0, "scale": [ -2, 1, 1 ] },
    { "name": "Parent", "matrix": [ 0.5,0,0,0, 0,0.5,0,0, 0,0,0.5,0, 0,0,0,1 ], "children": [ 4 ] },
    { "name": "Child", "camera": 0, "translation": [ 0, 0, 10 ] }
  ],
  "cameras": [ { "type": "orthographic",
                 "orthographic": { "xmag": 1, "ymag": 1, "znear": 0.1, "zfar": 100 } } ]
})");
    UsdStageRefPtr stage = openAssetStage(gltfPath.string());
    ASSERT_TRUE(stage);

    std::map<std::string, GfMatrix4d> cameras;
    for (const UsdPrim& prim : stage->Traverse()) {
        if (prim.GetTypeName() == TfToken("Camera")) {
            cameras[prim.GetParent().GetName()] =
              UsdGeomXformable(prim).ComputeLocalToWorldTransform(UsdTimeCode::Default());
        }
    }
    ASSERT_EQ(cameras.size(), 4u);
    for (const auto& [name, world] : cameras) {
        for (int axis = 0; axis < 3; axis++) {
            EXPECT_NEAR(world.GetRow3(axis).GetLength(), 1.0, 1e-5) << name;
        }
    }
    // The rotation, translation and mirroring stay
    EXPECT_NEAR(cameras["Scaled"][0][2], -0.96, 1e-5);
    EXPECT_NEAR(cameras["Scaled"][3][2], 5.0, 1e-5);
    EXPECT_NEAR(cameras["Mirrored"][0][0], -1.0, 1e-5);
    EXPECT_NEAR(cameras["Child"][3][2], 5.0, 1e-5);
}

// The scale of a node and of its parents moves a glTF light but does not change its emission, which
// a UsdLux light multiplies by the area of the scaled light.
TEST(GlTFSanityTests, LightIgnoresNodeScale)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    const std::filesystem::path gltfPath = tmp.path / "scaled_lights.gltf";
    writeFile(gltfPath, R"({
  "asset": { "version": "2.0" },
  "extensionsUsed": [ "KHR_lights_punctual" ],
  "extensions": { "KHR_lights_punctual": { "lights": [
    { "type": "spot", "intensity": 100, "spot": { "innerConeAngle": 0.2, "outerConeAngle": 0.5 } }
  ] } },
  "scene": 0,
  "scenes": [ { "nodes": [ 0, 1, 2 ] } ],
  "nodes": [
    { "name": "Plain", "extensions": { "KHR_lights_punctual": { "light": 0 } } },
    { "name": "Scaled", "translation": [ 0, 0, 5 ], "scale": [ 2, 3, 4 ],
      "rotation": [ 0, 0.6, 0, 0.8 ], "extensions": { "KHR_lights_punctual": { "light": 0 } } },
    { "name": "Parent", "scale": [ 0.1, 0.1, 0.1 ], "children": [ 3 ] },
    { "name": "Child", "translation": [ 0, 0, 10 ],
      "extensions": { "KHR_lights_punctual": { "light": 0 } } }
  ]
})");
    UsdStageRefPtr stage = openAssetStage(gltfPath.string());
    ASSERT_TRUE(stage);

    std::map<std::string, GfMatrix4d> lights;
    for (const UsdPrim& prim : stage->Traverse()) {
        if (prim.GetTypeName() == TfToken("SphereLight")) {
            lights[prim.GetParent().GetName()] =
              UsdGeomXformable(prim).ComputeLocalToWorldTransform(UsdTimeCode::Default());
        }
    }
    ASSERT_EQ(lights.size(), 3u);
    for (const auto& [name, world] : lights) {
        for (int axis = 0; axis < 3; axis++) {
            EXPECT_NEAR(world.GetRow3(axis).GetLength(), 1.0, 1e-5) << name;
        }
    }
    // The rotation and translation stay
    EXPECT_NEAR(lights["Scaled"][2][0], 0.96, 1e-5);
    EXPECT_NEAR(lights["Scaled"][3][2], 5.0, 1e-5);
    EXPECT_NEAR(lights["Child"][3][2], 1.0, 1e-5);
}

// KHR_materials_coat export — simple coat round-trip.
// ExtCoatSimple.gltf uses coatIor=1.5 and coatDarkeningFactor=0.0, which are both equal to
// the KHR_materials_clearcoat defaults.  On round-trip the exporter should therefore emit only
// KHR_materials_clearcoat (the simpler, more widely-supported extension) and NOT
// KHR_materials_coat.
TEST(GlTFSanityTests, ExportCoatSimple)
{
    UsdStageRefPtr stage = openAssetStage(assetDir + "ExtCoatSimple.gltf");
    ASSERT_TRUE(stage) << "Failed to open ExtCoatSimple.gltf";

    std::string outPath = assetDir + "ExportCoatSimple_out.gltf";
    stage->Export(outPath);

    std::string json = readExportedGltf(outPath);
    ASSERT_FALSE(json.empty()) << "Exported GLTF file is empty or could not be read: " << outPath;

    // Simple coat should be represented by KHR_materials_clearcoat.
    EXPECT_NE(json.find("\"KHR_materials_clearcoat\""), std::string::npos)
      << "KHR_materials_clearcoat should be present in exported GLTF for simple coat";

    // KHR_materials_coat must NOT be present — all coat data fits within clearcoat.
    // Note: "KHR_materials_coat" is not a substring of "KHR_materials_clearcoat",
    // so this check is unambiguous.
    EXPECT_EQ(json.find("\"KHR_materials_coat\""), std::string::npos)
      << "KHR_materials_coat should NOT be present when coat data fits within clearcoat";
}

// KHR_materials_coat export — advanced coat round-trip.
// ExtCoat.gltf uses coatIor=1.8 (≠ clearcoat default 1.5) and omits coatDarkeningFactor
// (defaults to 1.0 ≠ clearcoat equivalent 0.0).  These values cannot be represented by
// KHR_materials_clearcoat, so KHR_materials_coat must be present in the exported output.
TEST(GlTFSanityTests, ExportCoatAdvanced)
{
    UsdStageRefPtr stage = openAssetStage(assetDir + "ExtCoat.gltf");
    ASSERT_TRUE(stage) << "Failed to open ExtCoat.gltf";

    std::string outPath = assetDir + "ExportCoatAdvanced_out.gltf";
    stage->Export(outPath);

    std::string json = readExportedGltf(outPath);
    ASSERT_FALSE(json.empty()) << "Exported GLTF file is empty or could not be read: " << outPath;

    EXPECT_NE(json.find("\"KHR_materials_coat\""), std::string::npos)
      << "KHR_materials_coat should be present for advanced coat data (coatIor=1.8, "
         "coatDarkeningFactor=1.0)";
}

// KHR_texture_basisu: the KTX2 source of a texture is preferred over its fallback source and is
// passed through undecoded, also when it is the only source.
TEST(GlTFSanityTests, ImportKtx2TextureSource)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    // The KTX2 file identifier followed by an empty header: enough to check the bytes that are
    // passed through, as the importer does not decode the image.
    std::string ktx2("\xABKTX 20\xBB\r\n\x1A\n", 12);
    ktx2.resize(80, '\0');
    {
        std::ofstream file(tmp.path / "base.ktx2", std::ios::binary);
        file.write(ktx2.data(), static_cast<std::streamsize>(ktx2.size()));
    }
    writeSolidPng(tmp.path / "base.png", 2, 2, GfVec4f(1.0f, 0.0f, 0.0f, 1.0f));

    for (const char* textureJson :
         { R"({ "extensions": { "KHR_texture_basisu": { "source": 1 } } })",
           R"({ "source": 0, "extensions": { "KHR_texture_basisu": { "source": 1 } } })" }) {
        SCOPED_TRACE(textureJson);
        const std::filesystem::path gltfPath = tmp.path / "ktx2.gltf";
        writeFile(gltfPath,
                  std::string(R"({
  "asset": { "version": "2.0" },
  "extensionsUsed": [ "KHR_texture_basisu" ],
  "materials": [ { "name": "Textured",
                   "pbrMetallicRoughness": { "baseColorTexture": { "index": 0 } } } ],
  "textures": [ )") +
                    textureJson + R"( ],
  "images": [ { "uri": "base.png" }, { "uri": "base.ktx2", "mimeType": "image/ktx2" } ]
})");
        UsdStageRefPtr stage = openAssetStage(gltfPath.string());
        ASSERT_TRUE(stage);

        UsdData imported;
        ASSERT_TRUE(readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), imported, "import"));
        const Input* input = findTexturedBaseColor(imported);
        ASSERT_TRUE(input);
        ASSERT_GE(input->image, 0);
        const ImageAsset& image = imported.images[input->image];
        EXPECT_EQ(TfGetExtension(image.uri), "ktx2");
        EXPECT_EQ(image.format, ImageFormatKtx2);
        EXPECT_EQ(std::string(image.image.begin(), image.image.end()), ktx2);

        // Export writes the KTX2 image back as the KHR_texture_basisu source
        const std::filesystem::path exportPath = tmp.path / "exported.gltf";
        ASSERT_TRUE(stage->Export(exportPath.string()));
        const nlohmann::json exported = parseExportedGltf(exportPath.string());
        ASSERT_TRUE(exported.contains("textures"));
        const nlohmann::json& texture = exported.at("textures").at(0);
        EXPECT_FALSE(texture.contains("source"));
        const int source = texture.at("extensions").at("KHR_texture_basisu").at("source");
        EXPECT_EQ(exported.at("images").at(source).at("mimeType"), "image/ktx2");
        const nlohmann::json& required = exported.at("extensionsRequired");
        EXPECT_EQ(std::count(required.begin(), required.end(), "KHR_texture_basisu"), 1);
    }
}

// KHR_materials_diffuse_roughness export round-trip.
TEST(GlTFSanityTests, ExportExtDiffuseRoughness)
{
    UsdStageRefPtr stage = openAssetStage(assetDir + "ExtDiffuseRoughness.gltf");
    ASSERT_TRUE(stage) << "Failed to open ExtDiffuseRoughness.gltf";

    std::string outPath = assetDir + "ExportExtDiffuseRoughness_out.gltf";
    stage->Export(outPath);

    std::string json = readExportedGltf(outPath);
    ASSERT_FALSE(json.empty()) << "Exported GLTF file is empty or could not be read: " << outPath;

    EXPECT_NE(json.find("\"KHR_materials_diffuse_roughness\""), std::string::npos)
      << "KHR_materials_diffuse_roughness should be present in exported GLTF";
}

// KHR_materials_dispersion export round-trip.
TEST(GlTFSanityTests, ExportExtDispersion)
{
    UsdStageRefPtr stage = openAssetStage(assetDir + "ExtDispersion.gltf");
    ASSERT_TRUE(stage) << "Failed to open ExtDispersion.gltf";

    std::string outPath = assetDir + "ExportExtDispersion_out.gltf";
    stage->Export(outPath);

    std::string json = readExportedGltf(outPath);
    ASSERT_FALSE(json.empty()) << "Exported GLTF file is empty or could not be read: " << outPath;

    EXPECT_NE(json.find("\"KHR_materials_dispersion\""), std::string::npos)
      << "KHR_materials_dispersion should be present in exported GLTF";
}

// KHR_materials_fuzz export round-trip.
TEST(GlTFSanityTests, ExportExtFuzz)
{
    UsdStageRefPtr stage = openAssetStage(assetDir + "ExtFuzz.gltf");
    ASSERT_TRUE(stage) << "Failed to open ExtFuzz.gltf";

    std::string outPath = assetDir + "ExportExtFuzz_out.gltf";
    stage->Export(outPath);

    std::string json = readExportedGltf(outPath);
    ASSERT_FALSE(json.empty()) << "Exported GLTF file is empty or could not be read: " << outPath;

    EXPECT_NE(json.find("\"KHR_materials_fuzz\""), std::string::npos)
      << "KHR_materials_fuzz should be present in exported GLTF";
}

// KHR_lights_punctual intensities are candela (point, spot) and lux (directional). UsdLux
// intensities are luminance: a sphere or disk light of radius r has a luminous intensity of
// L * pi r^2 along its axis, and a distant light of the default 0.53 degree angle gives an
// illuminance of L * pi sin^2(0.265 degrees). Export must give back the glTF values.
TEST(GlTFSanityTests, LightIntensityUnits)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    const std::filesystem::path gltfPath = tmp.path / "lights.gltf";
    writeFile(gltfPath, R"({
  "asset": { "version": "2.0" },
  "extensionsUsed": [ "KHR_lights_punctual" ],
  "extensions": { "KHR_lights_punctual": { "lights": [
    { "type": "point", "intensity": 100, "color": [ 1, 1, 1 ] },
    { "type": "spot", "intensity": 100, "color": [ 1, 1, 1 ],
      "spot": { "innerConeAngle": 0.2, "outerConeAngle": 0.5 } },
    { "type": "directional", "intensity": 4, "color": [ 1, 1, 1 ] }
  ] } },
  "scene": 0,
  "scenes": [ { "nodes": [ 0, 1, 2 ] } ],
  "nodes": [
    { "extensions": { "KHR_lights_punctual": { "light": 0 } } },
    { "extensions": { "KHR_lights_punctual": { "light": 1 } } },
    { "extensions": { "KHR_lights_punctual": { "light": 2 } } }
  ]
})");
    UsdStageRefPtr stage = openAssetStage(gltfPath.string());
    ASSERT_TRUE(stage);

    constexpr double pi = 3.14159265358979323846;
    const double sunSolidAngle = pi * std::pow(std::sin(GfDegreesToRadians(0.53 / 2.0)), 2.0);
    std::map<std::string, double> expected = { { "SphereLight", 100.0 / (pi * 0.01 * 0.01) },
                                               { "DistantLight", 4.0 / sunSolidAngle } };
    int lightCount = 0;
    for (const UsdPrim& prim : stage->Traverse()) {
        auto it = expected.find(prim.GetTypeName().GetString());
        if (it == expected.end()) {
            continue;
        }
        float intensity = 0.0f;
        ASSERT_TRUE(prim.GetAttribute(TfToken("inputs:intensity")).Get(&intensity));
        EXPECT_NEAR(intensity / it->second, 1.0, 1e-4) << it->first;
        ++lightCount;
    }
    EXPECT_EQ(lightCount, 3);

    const std::string outPath = (tmp.path / "lights_out.gltf").string();
    ASSERT_TRUE(stage->Export(outPath));
    nlohmann::json exported = parseExportedGltf(outPath);
    nlohmann::json& lights = exported["extensions"]["KHR_lights_punctual"]["lights"];
    ASSERT_EQ(lights.size(), 3u);
    for (const nlohmann::json& light : lights) {
        const double intensity = light["intensity"].get<double>();
        if (light["type"] == "directional") {
            EXPECT_NEAR(intensity, 4.0, 4e-4);
        } else {
            EXPECT_NEAR(intensity, 100.0, 1e-2) << light["type"];
        }
    }
}

// A spot light emits like a point light inside its cone: a sphere light shaped by a cone, which
// exports back as a spot light
TEST(GlTFSanityTests, SpotLightIsShapedSphereLight)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    const std::filesystem::path gltfPath = tmp.path / "spot.gltf";
    writeFile(gltfPath, R"({
  "asset": { "version": "2.0" },
  "extensionsUsed": [ "KHR_lights_punctual" ],
  "extensions": { "KHR_lights_punctual": { "lights": [
    { "type": "spot", "intensity": 100, "spot": { "innerConeAngle": 0.2, "outerConeAngle": 0.5 } }
  ] } },
  "scene": 0,
  "scenes": [ { "nodes": [ 0 ] } ],
  "nodes": [ { "extensions": { "KHR_lights_punctual": { "light": 0 } } } ]
})");
    UsdStageRefPtr stage = openAssetStage(gltfPath.string());
    ASSERT_TRUE(stage);

    int lightCount = 0;
    for (const UsdPrim& prim : stage->Traverse()) {
        if (prim.GetTypeName() != "SphereLight") {
            continue;
        }
        ++lightCount;
        const TfTokenVector schemas = prim.GetAppliedSchemas();
        EXPECT_NE(std::find(schemas.begin(), schemas.end(), TfToken("ShapingAPI")), schemas.end());
        float angle = 0.0f;
        float softness = 0.0f;
        ASSERT_TRUE(prim.GetAttribute(TfToken("inputs:shaping:cone:angle")).Get(&angle));
        ASSERT_TRUE(prim.GetAttribute(TfToken("inputs:shaping:cone:softness")).Get(&softness));
        EXPECT_NEAR(angle, GfRadiansToDegrees(0.5), 1e-4);
        EXPECT_NEAR(softness, 0.6, 1e-5);
    }
    EXPECT_EQ(lightCount, 1);

    const std::string outPath = (tmp.path / "spot_out.gltf").string();
    ASSERT_TRUE(stage->Export(outPath));
    nlohmann::json exported = parseExportedGltf(outPath);
    nlohmann::json& lights = exported["extensions"]["KHR_lights_punctual"]["lights"];
    ASSERT_EQ(lights.size(), 1u);
    EXPECT_EQ(lights[0]["type"], "spot");
    EXPECT_NEAR(lights[0]["intensity"].get<double>(), 100.0, 1e-2);
    EXPECT_NEAR(lights[0]["spot"]["outerConeAngle"].get<double>(), 0.5, 1e-5);
    EXPECT_NEAR(lights[0]["spot"]["innerConeAngle"].get<double>(), 0.2, 1e-5);
}

// KHR_materials_iridescence export round-trip.
TEST(GlTFSanityTests, ExportExtIridescence)
{
    UsdStageRefPtr stage = openAssetStage(assetDir + "ExtIridescence.gltf");
    ASSERT_TRUE(stage) << "Failed to open ExtIridescence.gltf";

    std::string outPath = assetDir + "ExportExtIridescence_out.gltf";
    stage->Export(outPath);

    std::string json = readExportedGltf(outPath);
    ASSERT_FALSE(json.empty()) << "Exported GLTF file is empty or could not be read: " << outPath;

    EXPECT_NE(json.find("\"KHR_materials_iridescence\""), std::string::npos)
      << "KHR_materials_iridescence should be present in exported GLTF";
}

// Legacy volume-scatter inputs export using the current scatter extension.
// Returns a null JSON value if the extension is absent.
static nlohmann::json
getScatterExt(const nlohmann::json& gltf)
{
    try {
        return gltf.at("materials").at(0).at("extensions").at("KHR_materials_scatter");
    } catch (const nlohmann::json::out_of_range&) {
        return nullptr;
    }
}

// Legacy volume scattering exports as KHR_materials_scatter with unit strength.
//
// The source GLTF combines KHR_materials_transmission + KHR_materials_volume +
// KHR_materials_volume_scatter with both a multiscatterColorFactor [0.5, 0.7, 0.9] and a
// multiscatterColorTexture.
//
// On import, translateMultiscatterToSingleScatter multiplies each texel by the factor before
// applying the (nonlinear) conversion, then resets the scale to white.  This means the factor
// is fully consumed into the converted texture; transmission_scatter carries no residual scale.
//
// On re-export, the texture survives with a default-white multiscatter color factor.
TEST(GlTFSanityTests, ExportExtVolumeScatterTransmission)
{
    UsdStageRefPtr stage = openAssetStage(assetDir + "ExtVolumeScatterTransmission.gltf");
    ASSERT_TRUE(stage) << "Failed to open ExtVolumeScatterTransmission.gltf";

    std::string outPath = assetDir + "ExportExtVolumeScatterTransmission_out.gltf";
    stage->Export(outPath);

    nlohmann::json gltf = parseExportedGltf(outPath);
    ASSERT_FALSE(gltf.is_null()) << "Could not parse exported GLTF: " << outPath;

    // The round-trip should produce exactly one image: the re-converted multiscatter texture.
    // A second image would indicate the intermediate single-scatter image leaked into the output.
    ASSERT_TRUE(gltf.contains("images")) << "No images array in exported GLTF";
    EXPECT_EQ(gltf["images"].size(), 1u)
      << "Expected exactly 1 image; a second image suggests the intermediate singlescatter "
         "texture was incorrectly exported";

    nlohmann::json ext = getScatterExt(gltf);
    ASSERT_FALSE(ext.is_null()) << "KHR_materials_scatter not found in exported material";

    EXPECT_TRUE(ext.contains("multiscatterColorTexture"))
      << "multiscatterColorTexture missing — texture did not survive the round-trip";

    // The source factor [0.5, 0.7, 0.9] was baked into the texture pixels during import.
    // The re-exported factor should therefore be white [1, 1, 1] (no residual tint).
    EXPECT_EQ(ext.value("scatterStrengthFactor", 0.0), 1.0);
    const auto factor = ext.value("multiscatterColorFactor", nlohmann::json::array({ 1, 1, 1 }));
    ASSERT_EQ(factor.size(), 3u) << "multiscatterColorFactor should have 3 components";
    EXPECT_NEAR(factor[0].get<double>(), 1.0, 1e-4);
    EXPECT_NEAR(factor[1].get<double>(), 1.0, 1e-4);
    EXPECT_NEAR(factor[2].get<double>(), 1.0, 1e-4);
}

// KHR_materials_volume_scatter export round-trip — diffuse (KHR_materials_diffuse_transmission)
// variant.
//
// The source GLTF combines KHR_materials_diffuse_transmission + KHR_materials_volume +
// KHR_materials_volume_scatter with both a multiscatterColorFactor [0.5, 0.7, 0.9] and a
// multiscatterColorTexture.  On import the texture is stored directly on subsurface_color
// (no formula conversion needed) and the factor is stored as the texture scale.  On re-export
// both should be written back out with the factor value intact.
TEST(GlTFSanityTests, ExportExtVolumeScatterDiffuseTransmission)
{
    UsdStageRefPtr stage = openAssetStage(assetDir + "ExtVolumeScatterDiffuseTransmission.gltf");
    ASSERT_TRUE(stage) << "Failed to open ExtVolumeScatterDiffuseTransmission.gltf";

    std::string outPath = assetDir + "ExportExtVolumeScatterDiffuseTransmission_out.gltf";
    stage->Export(outPath);

    nlohmann::json gltf = parseExportedGltf(outPath);
    ASSERT_FALSE(gltf.is_null()) << "Could not parse exported GLTF: " << outPath;

    nlohmann::json ext = getScatterExt(gltf);
    ASSERT_FALSE(ext.is_null()) << "KHR_materials_scatter not found in exported material";

    EXPECT_TRUE(ext.contains("multiscatterColorTexture"))
      << "multiscatterColorTexture missing — texture did not survive the round-trip";
    EXPECT_EQ(ext.value("scatterStrengthFactor", 0.0), 1.0);

    ASSERT_TRUE(ext.contains("multiscatterColorFactor"))
      << "multiscatterColorFactor missing — factor was not re-exported alongside the texture";
    const auto& factor = ext["multiscatterColorFactor"];
    ASSERT_EQ(factor.size(), 3u) << "multiscatterColorFactor should have 3 components";
    EXPECT_NEAR(factor[0].get<double>(), 0.5, 1e-4);
    EXPECT_NEAR(factor[1].get<double>(), 0.7, 1e-4);
    EXPECT_NEAR(factor[2].get<double>(), 0.9, 1e-4);
}

static bool
readScatterTexture(const nlohmann::json& gltf,
                   const std::filesystem::path& directory,
                   const nlohmann::json& textureInfo,
                   adobe::usd::Image& image)
{
    const auto texture = textureInfo.at("index").get<size_t>();
    const auto source = gltf.at("textures").at(texture).at("source").get<size_t>();
    const auto uri = gltf.at("images").at(source).at("uri").get<std::string>();
    std::ifstream stream(directory / uri, std::ios::binary);
    if (!stream) {
        return false;
    }
    adobe::usd::ImageAsset asset;
    asset.format = adobe::usd::ImageFormatPng;
    asset.image.assign(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
    return image.read(asset);
}

static bool
sampleScatterColor(const adobe::usd::UsdData& data,
                   const adobe::usd::Input& input,
                   GfVec3f* color,
                   size_t pixel = 0)
{
    using namespace adobe::usd;
    if (input.isEmpty()) {
        *color = GfVec3f(0.0f);
        return true;
    }
    if (input.image < 0) {
        return getInputValue(input, color);
    }
    if (static_cast<size_t>(input.image) >= data.images.size()) {
        return false;
    }
    Image image;
    if (!image.read(data.images[input.image]) || image.channels < 3 ||
        pixel >= image.pixels.size() / image.channels) {
        return false;
    }
    for (int c = 0; c < 3; ++c) {
        const float sample = image.pixels[pixel * image.channels + c];
        const float value = input.colorspace == AdobeTokens->sRGB ? srgbToLinear(sample) : sample;
        (*color)[c] = value * input.scale[c] + input.bias[c];
    }
    return true;
}

static const adobe::usd::OpenPbrMaterial*
findMaterial(const adobe::usd::UsdData& data, const std::string& name)
{
    const auto& materials = data.openPbrMaterials;
    const auto it = std::find_if(materials.begin(), materials.end(), [&](const auto& material) {
        return material.name == name;
    });
    return it == materials.end() ? nullptr : &*it;
}

static const nlohmann::json*
findMaterial(const nlohmann::json& gltf, const std::string& name)
{
    const auto& materials = gltf.at("materials");
    const auto it = std::find_if(materials.begin(), materials.end(), [&](const auto& material) {
        return material.value("name", std::string()) == name;
    });
    return it == materials.end() ? nullptr : &*it;
}

static void
setMaterialVariants(nlohmann::json& gltf, const std::vector<nlohmann::json>& materials)
{
    gltf["materials"] = materials;
    auto& primitives = gltf.at("meshes").at(0).at("primitives");
    auto primitive = primitives.at(0);
    primitives = nlohmann::json::array();
    for (size_t i = 0; i < materials.size(); ++i) {
        primitive["material"] = i;
        primitives.push_back(primitive);
    }
}

static void
checkScatterRoundTrip(bool volumetric)
{
    using namespace adobe::usd;
    if (!isNativeOpenPbrProcessingEnabled()) {
        GTEST_SKIP() << "Scatter requires native OpenPBR processing";
    }
    for (bool textured : { false, true }) {
        for (float strength : { -1.0f, 0.0f, 0.4f, 1.0f }) {
            SCOPED_TRACE(
              TfStringPrintf("volume=%d texture=%d strength=%g", volumetric, textured, strength));
            ScopedTempDir tmp("usdff_scatter_");
            ASSERT_FALSE(tmp.path.empty());
            auto source = parseExportedGltf(assetDir + "TransmissionThinWalled.gltf");
            ASSERT_FALSE(source.is_null());
            std::filesystem::copy_file(std::filesystem::path(assetDir) / "Cube.bin",
                                       tmp.path / "Cube.bin");
            auto& material = source["materials"][0];
            material["name"] = "ScatterMaterial";
            material["pbrMetallicRoughness"]["baseColorFactor"] = { 1, 1, 1, 1 };
            material["extensions"]["KHR_materials_transmission"]["transmissionFactor"] = 0.9;
            auto& scatter = material["extensions"]["KHR_materials_scatter"];
            scatter = { { "multiscatterColorFactor", { 0.6, 0.7, 0.8 } },
                        { "scatterAnisotropy", 0.2 } };
            source["extensionsUsed"].push_back("KHR_materials_scatter");
            if (strength >= 0.0f) {
                scatter["scatterStrengthFactor"] = strength;
            }
            if (volumetric) {
                material["extensions"]["KHR_materials_volume"] = { { "thicknessFactor", 1.0 },
                                                                   { "attenuationDistance", 2.0 },
                                                                   { "attenuationColor",
                                                                     { 0.5, 0.7, 0.8 } } };
                source["extensionsUsed"].push_back("KHR_materials_volume");
            }
            if (textured) {
                Image image;
                ASSERT_TRUE(image.allocate(1, 1, 4));
                image.pixels = { 51.0f / 255.0f, 102.0f / 255.0f, 204.0f / 255.0f, 64.0f / 255.0f };
                ImageAsset asset;
                asset.format = ImageFormatPng;
                ASSERT_TRUE(image.write(asset));
                ASSERT_TRUE(writeBytes(tmp.path / "scatter.png",
                                       std::string(asset.image.begin(), asset.image.end())));
                source["images"] = { { { "uri", "scatter.png" } } };
                source["textures"] = { { { "source", 0 } } };
                scatter["scatterStrengthTexture"] = { { "index", 0 } };
                scatter["multiscatterColorTexture"] = { { "index", 0 } };
            }
            ASSERT_TRUE(writeBytes(tmp.path / "ScatterCase.gltf", source.dump()));
            auto stage = openAssetStage((tmp.path / "ScatterCase.gltf").string());
            ASSERT_TRUE(stage);
            auto shader = getOpenPbrSurfacePrim(stage, "/ScatterCase/Materials/ScatterMaterial");
            ASSERT_TRUE(shader);
            const float effectiveStrength =
              std::max(strength, 0.0f) * (textured ? 64.0f / 255.0f : 1.0f);
            if (!textured) {
                if (volumetric) {
                    GfVec3f imported;
                    ASSERT_TRUE(getShaderInput(shader, "transmission_scatter", &imported));
                    const GfVec3f attenuation(0.5f, 0.7f, 0.8f);
                    for (int c = 0; c < 3; ++c) {
                        EXPECT_NEAR(
                          imported[c],
                          multiscatterToSingleScatter((0.6f + c * 0.1f) * effectiveStrength, 0.2f) *
                            -std::log(attenuation[c]),
                          1e-5f);
                    }
                } else {
                    float specular, diffuse;
                    ASSERT_TRUE(getShaderInput(shader, "transmission_weight", &specular));
                    ASSERT_TRUE(getShaderInput(shader, "subsurface_weight", &diffuse));
                    EXPECT_NEAR(specular, 0.9f * (1.0f - effectiveStrength), 1e-6f);
                    EXPECT_NEAR((1.0f - specular) * diffuse, 0.9f * effectiveStrength, 1e-6f);
                }
            }
            const auto output = tmp.path / "ScatterExport.gltf";
            ASSERT_TRUE(stage->Export(output.string(), "", { { "embedImages", "false" } }));
            const auto gltf = parseExportedGltf(output.string());
            ASSERT_FALSE(gltf.is_null());
            const auto& extensions = gltf.at("materials").at(0).at("extensions");
            const auto& transmissionExt = extensions.at("KHR_materials_transmission");
            if (volumetric) {
                auto reimportedStage = openAssetStage(output.string());
                ASSERT_TRUE(reimportedStage);
                UsdData original, reimported;
                ASSERT_TRUE(readLayer(
                  ReadLayerOptions{}, *stage->GetRootLayer(), original, "scatterRoundTrip"));
                ASSERT_TRUE(readLayer(ReadLayerOptions{},
                                      *reimportedStage->GetRootLayer(),
                                      reimported,
                                      "scatterRoundTrip"));
                ASSERT_EQ(original.openPbrMaterials.size(), 1);
                ASSERT_EQ(reimported.openPbrMaterials.size(), 1);
                const auto& before = original.openPbrMaterials[0];
                const auto& after = reimported.openPbrMaterials[0];
                GfVec3f beforeScatter, afterScatter, beforeColor, afterColor;
                float beforeDepth, afterDepth;
                ASSERT_TRUE(
                  sampleScatterColor(original, before.transmission_scatter, &beforeScatter));
                ASSERT_TRUE(
                  sampleScatterColor(reimported, after.transmission_scatter, &afterScatter));
                ASSERT_TRUE(getInputValue(before.transmission_color, &beforeColor));
                ASSERT_TRUE(getInputValue(after.transmission_color, &afterColor));
                ASSERT_TRUE(getInputValue(before.transmission_depth, &beforeDepth));
                ASSERT_TRUE(getInputValue(after.transmission_depth, &afterDepth));
                EXPECT_NEAR(afterDepth, beforeDepth, 1e-5f);
                for (int c = 0; c < 3; ++c) {
                    EXPECT_NEAR(afterColor[c], beforeColor[c], 1e-5f);
                    EXPECT_NEAR(afterScatter[c], beforeScatter[c], textured ? 0.02f : 1e-5f);
                }
            }
            float exportedTransmission = transmissionExt.value("transmissionFactor", 0.0f);
            if (transmissionExt.contains("transmissionTexture")) {
                Image image;
                ASSERT_TRUE(readScatterTexture(
                  gltf, tmp.path, transmissionExt["transmissionTexture"], image));
                exportedTransmission *= image.pixels[0];
            }
            EXPECT_NEAR(exportedTransmission, 0.9f, 0.01f);
            if (!extensions.contains("KHR_materials_scatter")) {
                EXPECT_EQ(effectiveStrength, 0.0f);
                continue;
            }
            const auto& ext = extensions.at("KHR_materials_scatter");
            if (ext.contains("scatterStrengthTexture") ||
                ext.contains("multiscatterColorTexture")) {
                ASSERT_TRUE(ext.contains("scatterStrengthTexture"));
                ASSERT_TRUE(ext.contains("multiscatterColorTexture"));
                EXPECT_EQ(ext.at("scatterStrengthTexture"), ext.at("multiscatterColorTexture"));
            }
            float exportedStrength = ext.value("scatterStrengthFactor", 0.0f);
            if (ext.contains("scatterStrengthTexture")) {
                Image image;
                ASSERT_TRUE(
                  readScatterTexture(gltf, tmp.path, ext["scatterStrengthTexture"], image));
                ASSERT_EQ(image.channels, 4);
                exportedStrength *= image.pixels[3];
            }
            if (!volumetric) {
                EXPECT_NEAR(exportedStrength, effectiveStrength, 0.02f);
            }
            {
                auto factor =
                  ext.value("multiscatterColorFactor", nlohmann::json::array({ 1, 1, 1 }));
                Image image;
                if (ext.contains("multiscatterColorTexture")) {
                    ASSERT_TRUE(
                      readScatterTexture(gltf, tmp.path, ext["multiscatterColorTexture"], image));
                }
                const GfVec3f raw(0.2f, 0.4f, 0.8f);
                for (int c = 0; c < 3; ++c) {
                    const float color = factor[c].get<float>() *
                                        (image.isEmpty() ? 1.0f : srgbToLinear(image.pixels[c]));
                    const float expected = (0.6f + c * 0.1f) *
                                           (volumetric ? effectiveStrength : 1.0f) *
                                           (textured ? srgbToLinear(raw[c]) : 1.0f);
                    EXPECT_NEAR((volumetric ? exportedStrength : 1.0f) * color, expected, 0.02f);
                }
            }
            if (textured) {
                std::vector<bool> referenced(gltf.at("images").size(), false);
                for (const auto& texture : gltf.at("textures")) {
                    const auto index = texture.at("source").get<size_t>();
                    ASSERT_LT(index, referenced.size());
                    referenced[index] = true;
                }
                for (bool used : referenced) {
                    EXPECT_TRUE(used) << "An intermediate image leaked into the export";
                }
            }
        }
    }
}

TEST(GlTFSanityTests, ScatterStrengthThinWalledRoundTrip)
{
    checkScatterRoundTrip(false);
}

TEST(GlTFSanityTests, ScatterStrengthVolumetricRoundTrip)
{
    checkScatterRoundTrip(true);
}

TEST(GlTFSanityTests, TransmissionAndScatterStrengthTexturesRoundTrip)
{
    using namespace adobe::usd;
    if (!isNativeOpenPbrProcessingEnabled()) {
        GTEST_SKIP() << "Scatter requires native OpenPBR processing";
    }

    constexpr int width = 4;
    constexpr int height = 2;
    const std::vector<float> transmissionPixels = {
        0.0f, 1.0f,          64.0f / 255.0f, 128.0f / 255.0f, 192.0f / 255.0f,
        1.0f, 1.0f / 255.0f, 2.0f / 255.0f
    };
    const std::vector<float> strengthPixels = {
        1.0f, 0.0f, 192.0f / 255.0f, 64.0f / 255.0f, 128.0f / 255.0f, 1.0f, 32.0f / 255.0f, 1.0f
    };
    constexpr float tolerance = 3.0f / 255.0f;
    for (bool volumetric : { false, true }) {
        for (bool packed : { false, true }) {
            for (float factor : { 1.0f, 0.6f }) {
                SCOPED_TRACE(
                  TfStringPrintf("volume=%d packed=%d factor=%g", volumetric, packed, factor));
                ScopedTempDir tmp("usdff_dual_scatter_texture_");
                ASSERT_FALSE(tmp.path.empty());
                auto source = parseExportedGltf(assetDir + "TransmissionThinWalled.gltf");
                ASSERT_FALSE(source.is_null());
                std::filesystem::copy_file(std::filesystem::path(assetDir) / "Cube.bin",
                                           tmp.path / "Cube.bin");
                Image transmissionImage, strengthImage;
                ASSERT_TRUE(transmissionImage.allocate(width, height, 4));
                ASSERT_TRUE(strengthImage.allocate(width, height, 4));
                for (size_t p = 0; p < transmissionPixels.size(); ++p) {
                    transmissionImage.pixels[4 * p] = transmissionPixels[p];
                    transmissionImage.pixels[4 * p + 1] = 0.2f;
                    transmissionImage.pixels[4 * p + 2] = 0.8f;
                    transmissionImage.pixels[4 * p + 3] = packed ? strengthPixels[p] : 1.0f;
                    strengthImage.pixels[4 * p] = 1.0f - strengthPixels[p];
                    strengthImage.pixels[4 * p + 1] = 0.8f;
                    strengthImage.pixels[4 * p + 2] = 0.2f;
                    strengthImage.pixels[4 * p + 3] = strengthPixels[p];
                }
                ImageAsset transmissionAsset, strengthAsset;
                transmissionAsset.format = strengthAsset.format = ImageFormatPng;
                ASSERT_TRUE(transmissionImage.write(transmissionAsset));
                ASSERT_TRUE(strengthImage.write(strengthAsset));
                ASSERT_TRUE(writeBytes(
                  tmp.path / "transmission.png",
                  std::string(transmissionAsset.image.begin(), transmissionAsset.image.end())));
                ASSERT_TRUE(
                  writeBytes(tmp.path / "strength.png",
                             std::string(strengthAsset.image.begin(), strengthAsset.image.end())));
                source["images"] = { { { "uri", "transmission.png" } },
                                     { { "uri", "strength.png" } } };
                source["textures"] = { { { "source", 0 } }, { { "source", 1 } } };
                auto& material = source["materials"][0];
                material["name"] = "ScatterMaterial";
                material["pbrMetallicRoughness"]["baseColorFactor"] = { 1, 1, 1, 1 };
                material["extensions"]["KHR_materials_transmission"] = {
                    { "transmissionFactor", factor }, { "transmissionTexture", { { "index", 0 } } }
                };
                material["extensions"]["KHR_materials_scatter"] = {
                    { "scatterStrengthFactor", factor },
                    { "scatterStrengthTexture", { { "index", packed ? 0 : 1 } } },
                    { "multiscatterColorFactor", { 0.6, 0.7, 0.8 } },
                    { "scatterAnisotropy", 0.2 }
                };
                if (packed) {
                    material["extensions"]["KHR_materials_scatter"]["multiscatterColorTexture"] = {
                        { "index", 1 }
                    };
                }
                source["extensionsUsed"].push_back("KHR_materials_scatter");
                if (volumetric) {
                    material["extensions"]["KHR_materials_volume"] = {
                        { "thicknessFactor", 1.0 },
                        { "attenuationDistance", 2.0 },
                        { "attenuationColor", { 0.5, 0.7, 0.8 } }
                    };
                    source["extensionsUsed"].push_back("KHR_materials_volume");
                }
                ASSERT_TRUE(writeBytes(tmp.path / "DualTexture.gltf", source.dump()));
                auto stage = openAssetStage((tmp.path / "DualTexture.gltf").string());
                ASSERT_TRUE(stage);
                for (int cycle = 0; cycle < 2; ++cycle) {
                    SCOPED_TRACE(TfStringPrintf("cycle=%d", cycle));
                    UsdData imported;
                    ASSERT_TRUE(readLayer(ReadLayerOptions{},
                                          *stage->GetRootLayer(),
                                          imported,
                                          "dualTextureRoundTrip"));
                    ASSERT_EQ(imported.openPbrMaterials.size(), 1);
                    const auto& openPbr = imported.openPbrMaterials[0];
                    Image specular, subsurface;
                    ASSERT_GE(openPbr.transmission_weight.image, 0);
                    ASSERT_LT(static_cast<size_t>(openPbr.transmission_weight.image),
                              imported.images.size());
                    ASSERT_TRUE(specular.read(imported.images[openPbr.transmission_weight.image]));
                    ASSERT_EQ(specular.width, width);
                    ASSERT_EQ(specular.height, height);
                    if (!volumetric) {
                        ASSERT_GE(openPbr.subsurface_weight.image, 0);
                        ASSERT_LT(static_cast<size_t>(openPbr.subsurface_weight.image),
                                  imported.images.size());
                        ASSERT_TRUE(
                          subsurface.read(imported.images[openPbr.subsurface_weight.image]));
                        ASSERT_EQ(subsurface.width, width);
                        ASSERT_EQ(subsurface.height, height);
                    } else {
                        ASSERT_GE(openPbr.transmission_scatter.image, 0);
                        ASSERT_LT(static_cast<size_t>(openPbr.transmission_scatter.image),
                                  imported.images.size());
                        EXPECT_EQ(imported.images[openPbr.transmission_scatter.image].format,
                                  ImageFormatExr);
                    }
                    for (size_t p = 0; p < transmissionPixels.size(); ++p) {
                        SCOPED_TRACE(TfStringPrintf("import pixel=%zu", p));
                        const float transmission = transmissionPixels[p] * factor;
                        const float strength = strengthPixels[p] * factor;
                        const float specularWeight = specular.pixels[specular.channels * p] *
                                                     openPbr.transmission_weight.scale[0];
                        EXPECT_NEAR(specularWeight,
                                    volumetric ? transmission : transmission * (1.0f - strength),
                                    tolerance);
                        if (!volumetric) {
                            EXPECT_NEAR((1.0f - specularWeight) *
                                          subsurface.pixels[subsurface.channels * p] *
                                          openPbr.subsurface_weight.scale[0],
                                        transmission * strength,
                                        tolerance);
                        }
                    }

                    const auto output = tmp.path / ("Export" + std::to_string(cycle) + ".gltf");
                    ASSERT_TRUE(stage->Export(output.string(), "", { { "embedImages", "false" } }));
                    const auto gltf = parseExportedGltf(output.string());
                    for (const auto& image : gltf.at("images")) {
                        EXPECT_EQ(
                          std::filesystem::path(image.at("uri").get<std::string>()).extension(),
                          ".png");
                    }
                    const auto& extensions = gltf.at("materials").at(0).at("extensions");
                    const auto& transmissionExt = extensions.at("KHR_materials_transmission");
                    const auto& scatterExt = extensions.at("KHR_materials_scatter");
                    ASSERT_TRUE(scatterExt.contains("multiscatterColorTexture"));
                    ASSERT_TRUE(scatterExt.contains("scatterStrengthTexture"));
                    EXPECT_EQ(scatterExt.at("multiscatterColorTexture"),
                              scatterExt.at("scatterStrengthTexture"));
                    Image exportedTransmission, exportedColor;
                    ASSERT_TRUE(readScatterTexture(gltf,
                                                   tmp.path,
                                                   transmissionExt.at("transmissionTexture"),
                                                   exportedTransmission));
                    ASSERT_EQ(exportedTransmission.width, width);
                    ASSERT_EQ(exportedTransmission.height, height);
                    ASSERT_TRUE(readScatterTexture(
                      gltf, tmp.path, scatterExt.at("multiscatterColorTexture"), exportedColor));
                    ASSERT_EQ(exportedColor.width, width);
                    ASSERT_EQ(exportedColor.height, height);
                    ASSERT_EQ(exportedColor.channels, 4);
                    for (size_t p = 0; p < transmissionPixels.size(); ++p) {
                        SCOPED_TRACE(TfStringPrintf("export pixel=%zu", p));
                        const float transmission = transmissionPixels[p] * factor;
                        const float strength = strengthPixels[p] * factor;
                        const float actualTransmission =
                          exportedTransmission.pixels[p * exportedTransmission.channels] *
                          transmissionExt.value("transmissionFactor", 0.0f);
                        EXPECT_NEAR(actualTransmission, transmission, tolerance);
                        const float strengthFactor =
                          scatterExt.value("scatterStrengthFactor", 0.0f);
                        const auto colorFactor = scatterExt.value(
                          "multiscatterColorFactor", nlohmann::json::array({ 1, 1, 1 }));
                        for (int c = 0; c < 3; ++c) {
                            const float sourcePixel = !packed ? 1.0f
                                                      : c == 0
                                                        ? srgbToLinear(1.0f - strengthPixels[p])
                                                        : srgbToLinear(c == 1 ? 0.8f : 0.2f);
                            EXPECT_NEAR(
                              srgbToLinear(exportedColor.pixels[4 * p + c]) *
                                colorFactor[c].get<float>() * (volumetric ? strengthFactor : 1.0f),
                              (0.6f + c * 0.1f) * sourcePixel * (volumetric ? strength : 1.0f),
                              tolerance);
                        }
                        if (volumetric) {
                            EXPECT_EQ(exportedColor.pixels[4 * p + 3], 1.0f);
                        } else {
                            const float actualStrength =
                              exportedColor.pixels[4 * p + 3] * strengthFactor;
                            EXPECT_NEAR(actualTransmission * actualStrength,
                                        transmission * strength,
                                        tolerance);
                            // Strength is unobservable at zero transmission and less precise
                            // near zero after the imported lobe weights are quantized.
                            if (transmission >= 0.2f) {
                                EXPECT_NEAR(actualStrength, strength, tolerance);
                            }
                        }
                    }
                    stage = openAssetStage(output.string());
                    ASSERT_TRUE(stage);
                }
            }
        }
    }
}

TEST(GlTFSanityTests, ThinWalledTransmissionTintWithWeightTextureRoundTrip)
{
    using namespace adobe::usd;
    if (!isNativeOpenPbrProcessingEnabled()) {
        GTEST_SKIP() << "Transmission round trips require native OpenPBR processing";
    }
    const GfVec3f tint(
      srgbToLinear(234.0f / 255.0f), srgbToLinear(158.0f / 255.0f), srgbToLinear(158.0f / 255.0f));
    for (bool colorTexture : { false, true }) {
        for (bool zeroTransmission : { false, true }) {
            for (float opacity : { 1.0f, 0.4f }) {
                SCOPED_TRACE(TfStringPrintf("colorTexture=%d zeroTransmission=%d opacity=%g",
                                            colorTexture,
                                            zeroTransmission,
                                            opacity));
                ScopedTempDir tmp("usdff_transmission_tint_");
                ASSERT_FALSE(tmp.path.empty());
                auto source = parseExportedGltf(assetDir + "TransmissionThinWalled.gltf");
                ASSERT_FALSE(source.is_null());
                std::filesystem::copy_file(std::filesystem::path(assetDir) / "Cube.bin",
                                           tmp.path / "Cube.bin");
                Image weights, white;
                ASSERT_TRUE(weights.allocate(4, 1, 1));
                ASSERT_TRUE(white.allocate(4, 1, 3));
                weights.pixels = zeroTransmission ? std::vector<float>(4, 0.0f)
                                                  : std::vector<float>{ 0.0f, 0.25f, 0.5f, 1.0f };
                white.set(1.0f, 1.0f, 1.0f, 1.0f);
                ImageAsset weightsAsset, whiteAsset;
                weightsAsset.format = whiteAsset.format = ImageFormatPng;
                ASSERT_TRUE(weights.write(weightsAsset));
                ASSERT_TRUE(white.write(whiteAsset));
                ASSERT_TRUE(
                  writeBytes(tmp.path / "weights.png",
                             std::string(weightsAsset.image.begin(), weightsAsset.image.end())));
                ASSERT_TRUE(
                  writeBytes(tmp.path / "white.png",
                             std::string(whiteAsset.image.begin(), whiteAsset.image.end())));
                source["images"] = { { { "uri", "weights.png" } }, { { "uri", "white.png" } } };
                source["textures"] = { { { "source", 0 } }, { { "source", 1 } } };
                auto& material = source["materials"][0];
                material["name"] = "TintedMaterial";
                material["pbrMetallicRoughness"]["baseColorFactor"] = {
                    tint[0], tint[1], tint[2], opacity
                };
                if (colorTexture) {
                    material["pbrMetallicRoughness"]["baseColorTexture"] = { { "index", 1 } };
                }
                if (opacity < 1.0f) {
                    material["alphaMode"] = "BLEND";
                }
                material["extensions"]["KHR_materials_transmission"] = {
                    { "transmissionFactor", 0.9 }, { "transmissionTexture", { { "index", 0 } } }
                };
                ASSERT_TRUE(writeBytes(tmp.path / "Tinted.gltf", source.dump()));
                auto stage = openAssetStage((tmp.path / "Tinted.gltf").string());
                ASSERT_TRUE(stage);
                auto shader =
                  UsdShadeShader(getOpenPbrSurfacePrim(stage, "/Tinted/Materials/TintedMaterial"));
                ASSERT_TRUE(shader);
                shader.CreateInput(TfToken("transmission_scatter"), SdfValueTypeNames->Color3f)
                  .Set(GfVec3f(0.0f));
                shader.CreateInput(TfToken("subsurface_weight"), SdfValueTypeNames->Float)
                  .Set(0.0f);
                if (opacity == 1.0f) {
                    shader.GetPrim().RemoveProperty(TfToken("inputs:geometry_opacity"));
                }

                for (int cycle = 0; cycle < 3; ++cycle) {
                    SCOPED_TRACE(TfStringPrintf("cycle=%d", cycle));
                    UsdData imported;
                    ASSERT_TRUE(readLayer(ReadLayerOptions{},
                                          *stage->GetRootLayer(),
                                          imported,
                                          "transmissionTintRoundTrip"));
                    ASSERT_EQ(imported.openPbrMaterials.size(), 1);
                    const auto& m = imported.openPbrMaterials[0];
                    if (!zeroTransmission) {
                        ASSERT_GE(m.transmission_weight.image, 0);
                        ASSERT_LT(static_cast<size_t>(m.transmission_weight.image),
                                  imported.images.size());
                        Image weight;
                        ASSERT_TRUE(weight.read(imported.images[m.transmission_weight.image]));
                        ASSERT_EQ(weight.width, 4);
                        ASSERT_EQ(weight.height, 1);
                        const int channel = token2Channel(m.transmission_weight.channel);
                        ASSERT_GE(channel, 0);
                        ASSERT_LT(channel, weight.channels);
                        for (int p = 0; p < 4; ++p) {
                            EXPECT_NEAR(weight.pixels[p * weight.channels + channel] *
                                            m.transmission_weight.scale[channel] +
                                          m.transmission_weight.bias[channel],
                                        weights.pixels[p] * 0.9f,
                                        2.0f / 255.0f);
                        }
                    }
                    for (const Input* input : { &m.base_color, &m.transmission_color }) {
                        SCOPED_TRACE(input == &m.base_color ? "base_color" : "transmission_color");
                        Image image;
                        GfVec3f constant;
                        if (input->image >= 0) {
                            ASSERT_LT(static_cast<size_t>(input->image), imported.images.size());
                            ASSERT_TRUE(image.read(imported.images[input->image]));
                            ASSERT_GE(image.channels, 3);
                        } else {
                            ASSERT_TRUE(getInputValue(*input, &constant));
                        }
                        const int count = image.isEmpty() ? 1 : image.width * image.height;
                        for (int p = 0; p < count; ++p) {
                            for (int c = 0; c < 3; ++c) {
                                const float value =
                                  image.isEmpty()
                                    ? constant[c]
                                    : (input->colorspace == AdobeTokens->raw
                                         ? image.pixels[p * image.channels + c]
                                         : srgbToLinear(image.pixels[p * image.channels + c])) *
                                          input->scale[c] +
                                        input->bias[c];
                                EXPECT_NEAR(
                                  linearToSRGB(value) * 255.0f, c == 0 ? 234.0f : 158.0f, 0.5f);
                            }
                        }
                    }
                    if (cycle == 2) {
                        break;
                    }
                    const auto output =
                      tmp.path / ("TintedExport" + std::to_string(cycle) + ".gltf");
                    ASSERT_TRUE(stage->Export(output.string(), "", { { "embedImages", "false" } }));
                    const auto gltf = parseExportedGltf(output.string());
                    const auto& exportedMaterial = gltf.at("materials").at(0);
                    const auto& pbr = exportedMaterial.at("pbrMetallicRoughness");
                    const auto factor =
                      pbr.value("baseColorFactor", nlohmann::json::array({ 1, 1, 1, 1 }));
                    EXPECT_NEAR(factor[3].get<float>(), opacity, 1e-6f);
                    if (pbr.contains("baseColorTexture") && !zeroTransmission) {
                        for (int c = 0; c < 3; ++c) {
                            EXPECT_EQ(factor[c].get<float>(), 1.0f)
                              << "The adjusted texture already contains the transmission tint";
                        }
                    }
                    stage = openAssetStage(output.string());
                    ASSERT_TRUE(stage);
                }
            }
        }
    }
}

TEST(GlTFSanityTests, OpenPbrTransmissionValuesSurviveRepeatedRoundTrips)
{
    using namespace adobe::usd;
    if (!isNativeOpenPbrProcessingEnabled()) {
        GTEST_SKIP() << "Transmission round trips require native OpenPBR processing";
    }

    // The reported application colors are sRGB; OpenPBR shader values are linear.
    const GfVec3f reportedColor(
      srgbToLinear(163.0f / 255.0f), srgbToLinear(185.0f / 255.0f), srgbToLinear(169.0f / 255.0f));
    const GfVec3f reportedScatter(
      srgbToLinear(196.0f / 255.0f), srgbToLinear(213.0f / 255.0f), srgbToLinear(241.0f / 255.0f));
    struct TransmissionInputs
    {
        GfVec3f color;
        GfVec3f scatter;
    };
    struct TransmissionCase
    {
        std::string name;
        GfVec3f color;
        GfVec3f scatter;
        float depth;
        float anisotropy;
    };
    std::vector<TransmissionCase> cases;
    ScopedTempDir tmp("usdff_transmission_roundtrip_");
    ASSERT_FALSE(tmp.path.empty());
    auto stage = UsdStage::CreateInMemory();
    for (const auto& inputs :
         { TransmissionInputs{ reportedColor, reportedScatter },
           TransmissionInputs{ GfVec3f(1.0f, 0.7f, 0.8f), GfVec3f(0.0f, 0.1f, 0.1f) },
           TransmissionInputs{ reportedColor, GfVec3f(0.0f) },
           TransmissionInputs{ GfVec3f(1.0f), GfVec3f(0.0f) } }) {
        const auto& color = inputs.color;
        const auto& scatter = inputs.scatter;
        for (float depth : { 0.25f, 2.0f, 10.0f }) {
            for (float anisotropy : { 0.0f, 0.2f }) {
                const float expectedAnisotropy = scatter == GfVec3f(0.0f) ? 0.0f : anisotropy;
                const std::string name = "Transmission_" + std::to_string(cases.size());
                cases.push_back({ name, color, scatter, depth, expectedAnisotropy });
                UsdGeomMesh mesh = UsdGeomMesh::Define(stage, SdfPath("/Mesh_" + name));
                mesh.CreatePointsAttr(VtValue(VtVec3fArray{
                  { 0.0f, 0.0f, 0.0f }, { 1.0f, 0.0f, 0.0f }, { 0.0f, 1.0f, 0.0f } }));
                mesh.CreateFaceVertexCountsAttr(VtValue(VtIntArray{ 3 }));
                mesh.CreateFaceVertexIndicesAttr(VtValue(VtIntArray{ 0, 1, 2 }));
                auto material = UsdShadeMaterial::Define(stage, SdfPath("/" + name));
                auto shader = UsdShadeShader::Define(stage, SdfPath("/" + name + "/Surface"));
                shader.CreateIdAttr(VtValue(MtlXTokens->ND_open_pbr_surface_surfaceshader));
                shader.CreateInput(TfToken("base_color"), SdfValueTypeNames->Color3f)
                  .Set(GfVec3f(1.0f));
                shader.CreateInput(TfToken("geometry_thin_walled"), SdfValueTypeNames->Bool)
                  .Set(false);
                shader.CreateInput(TfToken("volumeThickness"), SdfValueTypeNames->Float).Set(1.0f);
                shader.CreateInput(TfToken("transmission_weight"), SdfValueTypeNames->Float)
                  .Set(0.9f);
                shader.CreateInput(TfToken("transmission_depth"), SdfValueTypeNames->Float)
                  .Set(depth);
                shader.CreateInput(TfToken("transmission_color"), SdfValueTypeNames->Color3f)
                  .Set(color);
                shader.CreateInput(TfToken("transmission_scatter"), SdfValueTypeNames->Color3f)
                  .Set(scatter);
                shader
                  .CreateInput(TfToken("transmission_scatter_anisotropy"), SdfValueTypeNames->Float)
                  .Set(expectedAnisotropy);
                material.CreateSurfaceOutput(TfToken("mtlx"))
                  .ConnectToSource(shader.CreateOutput(TfToken("out"), SdfValueTypeNames->Token));
                UsdShadeMaterialBindingAPI::Apply(mesh.GetPrim()).Bind(material);
            }
        }
    }
    ASSERT_EQ(cases.size(), 24u);
    for (int cycle = 0; cycle < 3; ++cycle) {
        SCOPED_TRACE(TfStringPrintf("cycle=%d", cycle));
        const auto output = tmp.path / ("RoundTrip" + std::to_string(cycle) + ".gltf");
        ASSERT_TRUE(stage->Export(output.string()));
        stage = openAssetStage(output.string());
        ASSERT_TRUE(stage);
        UsdData imported;
        ASSERT_TRUE(
          readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), imported, "transmissionRoundTrip"));
        ASSERT_EQ(imported.openPbrMaterials.size(), cases.size());
        for (const auto& testCase : cases) {
            const auto& color = testCase.color;
            const auto& scatter = testCase.scatter;
            const float depth = testCase.depth;
            const float expectedAnisotropy = testCase.anisotropy;
            SCOPED_TRACE(
              TfStringPrintf("%s depth=%g anisotropy=%g color=(%g,%g,%g) scatter=(%g,%g,%g)",
                             testCase.name.c_str(),
                             depth,
                             expectedAnisotropy,
                             color[0],
                             color[1],
                             color[2],
                             scatter[0],
                             scatter[1],
                             scatter[2]));
            const auto* material = findMaterial(imported, testCase.name);
            ASSERT_NE(material, nullptr);
            const auto& actual = *material;
            GfVec3f actualColor, actualScatter;
            float actualDepth, actualAnisotropy = 0.0f;
            ASSERT_TRUE(getInputValue(actual.transmission_color, &actualColor));
            ASSERT_TRUE(sampleScatterColor(imported, actual.transmission_scatter, &actualScatter));
            ASSERT_TRUE(getInputValue(actual.transmission_depth, &actualDepth));
            if (!actual.transmission_scatter_anisotropy.isEmpty()) {
                ASSERT_TRUE(
                  getInputValue(actual.transmission_scatter_anisotropy, &actualAnisotropy));
            }
            const float expectedDepth = color == GfVec3f(1.0f) ? 0.0f : depth;
            EXPECT_NEAR(actualDepth, expectedDepth, 1e-5f * depth);
            EXPECT_NEAR(actualAnisotropy, expectedAnisotropy, 1e-6f);
            for (int c = 0; c < 3; ++c) {
                EXPECT_NEAR(actualColor[c], color[c], 1e-5f);
                EXPECT_NEAR(actualScatter[c], scatter[c], 1e-5f);
                EXPECT_NEAR(
                  linearToSRGB(actualColor[c]) * 255.0f, linearToSRGB(color[c]) * 255.0f, 0.5f);
                EXPECT_NEAR(
                  linearToSRGB(actualScatter[c]) * 255.0f, linearToSRGB(scatter[c]) * 255.0f, 0.5f);
            }
        }
    }
}

TEST(GlTFSanityTests, VolumetricScatterWithTransmissionWeightTextureRoundTrip)
{
    using namespace adobe::usd;
    if (!isNativeOpenPbrProcessingEnabled()) {
        GTEST_SKIP() << "Transmission round trips require native OpenPBR processing";
    }
    const GfVec3f color(
      srgbToLinear(163.0f / 255.0f), srgbToLinear(185.0f / 255.0f), srgbToLinear(169.0f / 255.0f));
    const GfVec3f scatter(
      srgbToLinear(196.0f / 255.0f), srgbToLinear(213.0f / 255.0f), srgbToLinear(241.0f / 255.0f));
    for (bool texturedScatter : { false, true }) {
        for (float fallback : { 0.0f, 0.5f, 1.0f }) {
            SCOPED_TRACE(
              TfStringPrintf("texturedScatter=%d fallback=%g", texturedScatter, fallback));
            ScopedTempDir tmp("usdff_volume_weight_texture_");
            ASSERT_FALSE(tmp.path.empty());
            Image weights, scatterImage;
            ASSERT_TRUE(weights.allocate(4, 1, 1));
            ASSERT_TRUE(scatterImage.allocate(4, 1, 3));
            weights.pixels = { 0.0f, 64.0f / 255.0f, 192.0f / 255.0f, 1.0f };
            for (int p = 0; p < 4; ++p) {
                for (int c = 0; c < 3; ++c) {
                    scatterImage.pixels[3 * p + c] = scatter[c] * (1.0f - 0.2f * p);
                }
            }
            ImageAsset weightsAsset, scatterAsset;
            weightsAsset.format = ImageFormatPng;
            scatterAsset.format = ImageFormatExr;
            ASSERT_TRUE(weights.write(weightsAsset));
            ASSERT_TRUE(scatterImage.write(scatterAsset));
            ASSERT_TRUE(
              writeBytes(tmp.path / "weights.png",
                         std::string(weightsAsset.image.begin(), weightsAsset.image.end())));
            ASSERT_TRUE(
              writeBytes(tmp.path / "scatter.exr",
                         std::string(scatterAsset.image.begin(), scatterAsset.image.end())));

            auto stage = UsdStage::CreateInMemory();
            auto mesh = UsdGeomMesh::Define(stage, SdfPath("/Mesh"));
            mesh.CreatePointsAttr(VtValue(
              VtVec3fArray{ { 0.0f, 0.0f, 0.0f }, { 1.0f, 0.0f, 0.0f }, { 0.0f, 1.0f, 0.0f } }));
            mesh.CreateFaceVertexCountsAttr(VtValue(VtIntArray{ 3 }));
            mesh.CreateFaceVertexIndicesAttr(VtValue(VtIntArray{ 0, 1, 2 }));
            UsdGeomPrimvarsAPI(mesh)
              .CreatePrimvar(TfToken("st"), SdfValueTypeNames->TexCoord2fArray, TfToken("vertex"))
              .Set(VtVec2fArray{ { 0.0f, 0.0f }, { 1.0f, 0.0f }, { 0.0f, 1.0f } });
            auto material = UsdShadeMaterial::Define(stage, SdfPath("/Material"));
            auto shader = UsdShadeShader::Define(stage, SdfPath("/Material/Surface"));
            shader.CreateIdAttr(VtValue(MtlXTokens->ND_open_pbr_surface_surfaceshader));
            shader.CreateInput(TfToken("base_color"), SdfValueTypeNames->Color3f)
              .Set(GfVec3f(1.0f));
            shader.CreateInput(TfToken("geometry_thin_walled"), SdfValueTypeNames->Bool).Set(false);
            shader.CreateInput(TfToken("volumeThickness"), SdfValueTypeNames->Float).Set(1.0f);
            shader.CreateInput(TfToken("subsurface_weight"), SdfValueTypeNames->Float).Set(0.0f);
            shader.CreateInput(TfToken("transmission_depth"), SdfValueTypeNames->Float).Set(2.0f);
            shader.CreateInput(TfToken("transmission_color"), SdfValueTypeNames->Color3f)
              .Set(color);
            shader.CreateInput(TfToken("transmission_scatter_anisotropy"), SdfValueTypeNames->Float)
              .Set(0.2f);
            auto texcoord = UsdShadeShader::Define(stage, SdfPath("/Material/Texcoord"));
            texcoord.CreateIdAttr(VtValue(MtlXTokens->ND_texcoord_vector2));
            texcoord.CreateInput(TfToken("index"), SdfValueTypeNames->Int).Set(0);
            auto st = texcoord.CreateOutput(TfToken("out"), SdfValueTypeNames->Float2);
            auto weightTexture =
              UsdShadeShader::Define(stage, SdfPath("/Material/TransmissionWeight"));
            weightTexture.CreateIdAttr(VtValue(MtlXTokens->ND_UsdUVTexture_23));
            weightTexture.CreateInput(TfToken("st"), SdfValueTypeNames->Float2).ConnectToSource(st);
            weightTexture.CreateInput(TfToken("file"), SdfValueTypeNames->Asset)
              .Set(SdfAssetPath((tmp.path / "weights.png").string()));
            weightTexture.CreateInput(TfToken("fallback"), SdfValueTypeNames->Float4)
              .Set(GfVec4f(fallback));
            shader.CreateInput(TfToken("transmission_weight"), SdfValueTypeNames->Float)
              .ConnectToSource(weightTexture.CreateOutput(TfToken("r"), SdfValueTypeNames->Float));
            auto scatterInput =
              shader.CreateInput(TfToken("transmission_scatter"), SdfValueTypeNames->Color3f);
            if (texturedScatter) {
                auto texture = UsdShadeShader::Define(stage, SdfPath("/Material/Scatter"));
                texture.CreateIdAttr(VtValue(MtlXTokens->ND_UsdUVTexture_23));
                texture.CreateInput(TfToken("st"), SdfValueTypeNames->Float2).ConnectToSource(st);
                texture.CreateInput(TfToken("file"), SdfValueTypeNames->Asset)
                  .Set(SdfAssetPath((tmp.path / "scatter.exr").string()));
                scatterInput.ConnectToSource(
                  texture.CreateOutput(TfToken("rgb"), SdfValueTypeNames->Color3f));
            } else {
                scatterInput.Set(scatter);
            }
            material.CreateSurfaceOutput(TfToken("mtlx"))
              .ConnectToSource(shader.CreateOutput(TfToken("out"), SdfValueTypeNames->Token));
            UsdShadeMaterialBindingAPI::Apply(mesh.GetPrim()).Bind(material);

            const GfVec3f subsurfaceColor(0.1f, 0.2f, 0.3f);
            shader.GetInput(TfToken("subsurface_weight")).Set(0.4f);
            shader.CreateInput(TfToken("subsurface_color"), SdfValueTypeNames->Color3f)
              .Set(subsurfaceColor);
            shader.CreateInput(TfToken("subsurface_radius"), SdfValueTypeNames->Float).Set(2.0f);
            const auto mixedOutput = tmp.path / "Mixed.gltf";
            ASSERT_TRUE(stage->Export(mixedOutput.string(), "", { { "embedImages", "false" } }));
            const auto mixed = parseExportedGltf(mixedOutput.string());
            const auto& mixedExt =
              mixed.at("materials").at(0).at("extensions").at("KHR_materials_scatter");
            ASSERT_TRUE(mixedExt.contains("multiscatterColorTexture"));
            Image mixedColor;
            ASSERT_TRUE(readScatterTexture(
              mixed, tmp.path, mixedExt.at("multiscatterColorTexture"), mixedColor));
            ASSERT_EQ(mixedColor.width, 4);
            ASSERT_EQ(mixedColor.height, 1);
            ASSERT_EQ(mixedColor.channels, 4);
            const auto mixedFactor =
              mixedExt.value("multiscatterColorFactor", nlohmann::json::array({ 1, 1, 1 }));
            for (int p = 0; p < 4; ++p) {
                const float t = weights.pixels[p];
                const float fraction = t / (t + 0.4f * (1.0f - t));
                for (int c = 0; c < 3; ++c) {
                    const float sourceScatter =
                      texturedScatter ? scatterImage.pixels[3 * p + c] : scatter[c];
                    const float multiscatter =
                      singleScatterToMultiscatter(sourceScatter / -std::log(color[c]), 0.2f);
                    EXPECT_NEAR(srgbToLinear(mixedColor.pixels[4 * p + c]) *
                                  mixedFactor[c].get<float>(),
                                subsurfaceColor[c] * (1.0f - fraction) + multiscatter * fraction,
                                3.0f / 255.0f);
                }
            }
            shader.GetInput(TfToken("subsurface_weight")).Set(0.0f);

            for (int cycle = 0; cycle < 3; ++cycle) {
                SCOPED_TRACE(TfStringPrintf("cycle=%d", cycle));
                UsdData imported;
                ASSERT_TRUE(readLayer(ReadLayerOptions{},
                                      *stage->GetRootLayer(),
                                      imported,
                                      "volumetricWeightTextureRoundTrip"));
                ASSERT_EQ(imported.openPbrMaterials.size(), 1);
                const auto& actual = imported.openPbrMaterials[0];
                GfVec3f actualColor;
                float depth = 0.0f;
                ASSERT_TRUE(getInputValue(actual.transmission_color, &actualColor));
                ASSERT_TRUE(getInputValue(actual.transmission_depth, &depth));
                EXPECT_NEAR(depth, 2.0f, 1e-5f);
                for (int c = 0; c < 3; ++c) {
                    EXPECT_NEAR(actualColor[c], color[c], 1e-5f);
                }
                ASSERT_GE(actual.transmission_weight.image, 0);
                ASSERT_LT(static_cast<size_t>(actual.transmission_weight.image),
                          imported.images.size());
                Image actualWeight;
                ASSERT_TRUE(actualWeight.read(imported.images[actual.transmission_weight.image]));
                ASSERT_EQ(actualWeight.width, 4);
                ASSERT_EQ(actualWeight.height, 1);
                for (int p = 0; p < 4; ++p) {
                    SCOPED_TRACE(TfStringPrintf("pixel=%d", p));
                    EXPECT_NEAR(actualWeight.pixels[p * actualWeight.channels] *
                                    actual.transmission_weight.scale[0] +
                                  actual.transmission_weight.bias[0],
                                weights.pixels[p],
                                1.0f / 255.0f);
                    GfVec3f actualScatter;
                    ASSERT_TRUE(
                      sampleScatterColor(imported, actual.transmission_scatter, &actualScatter, p));
                    for (int c = 0; c < 3; ++c) {
                        const float expected =
                          texturedScatter ? scatterImage.pixels[3 * p + c] : scatter[c];
                        EXPECT_NEAR(
                          actualScatter[c], expected, texturedScatter ? 1.5f / 255.0f : 1e-5f);
                        EXPECT_NEAR(linearToSRGB(actualScatter[c]) * 255.0f,
                                    linearToSRGB(expected) * 255.0f,
                                    texturedScatter ? 1.0f : 0.5f);
                    }
                }
                if (cycle == 2) {
                    break;
                }
                const auto output = tmp.path / ("Volume" + std::to_string(cycle) + ".gltf");
                ASSERT_TRUE(stage->Export(output.string(), "", { { "embedImages", "false" } }));
                const auto gltf = parseExportedGltf(output.string());
                const auto& extensions = gltf.at("materials").at(0).at("extensions");
                ASSERT_TRUE(extensions.contains("KHR_materials_scatter"));
                const auto& ext = extensions.at("KHR_materials_scatter");
                EXPECT_EQ(ext.value("scatterStrengthFactor", 0.0f), 1.0f);
                if (!texturedScatter) {
                    EXPECT_FALSE(ext.contains("multiscatterColorTexture"))
                      << "Transmission weight must not turn a constant medium color into a texture";
                }
                stage = openAssetStage(output.string());
                ASSERT_TRUE(stage);
            }
        }
    }
}

TEST(GlTFSanityTests, VolumeAttenuationControlsSurfaceTintMapping)
{
    using namespace adobe::usd;
    if (!isNativeOpenPbrProcessingEnabled()) {
        GTEST_SKIP() << "Attenuation mapping requires native OpenPBR processing";
    }
    const GfVec3f baseColor(0.8f, 0.3f, 0.1f);
    struct AttenuationCase
    {
        std::string name;
        bool colored;
        double distance;
        std::string scatterExtension;
    };
    std::vector<AttenuationCase> cases;
    std::vector<nlohmann::json> materials;
    ScopedTempDir tmp("usdff_attenuation_mapping_");
    ASSERT_FALSE(tmp.path.empty());
    auto source = parseExportedGltf(assetDir + "TransmissionThinWalled.gltf");
    ASSERT_FALSE(source.is_null());
    std::filesystem::copy_file(std::filesystem::path(assetDir) / "Cube.bin", tmp.path / "Cube.bin");
    const auto prototype = source.at("materials").at(0);
    source["extensionsUsed"] = { "KHR_materials_transmission",
                                 "KHR_materials_volume",
                                 "KHR_materials_scatter",
                                 "KHR_materials_volume_scatter" };
    for (bool coloredAttenuation : { false, true }) {
        for (double distance : { -1.0, 2.0, 1.0e100 }) {
            for (const std::string& scatterExtension :
                 { std::string(),
                   std::string("KHR_materials_scatter"),
                   std::string("KHR_materials_volume_scatter") }) {
                const GfVec3f attenuationColor =
                  coloredAttenuation ? GfVec3f(0.5f, 0.7f, 0.9f) : GfVec3f(1.0f);
                const std::string name = "Attenuation_" + std::to_string(cases.size());
                cases.push_back({ name, coloredAttenuation, distance, scatterExtension });
                auto material = prototype;
                material["name"] = name;
                material["pbrMetallicRoughness"]["baseColorFactor"] = {
                    baseColor[0], baseColor[1], baseColor[2], 1.0f
                };
                auto& volume = material["extensions"]["KHR_materials_volume"];
                volume = { { "thicknessFactor", 1.0 },
                           { "attenuationColor",
                             { attenuationColor[0], attenuationColor[1], attenuationColor[2] } } };
                if (distance > 0.0) {
                    volume["attenuationDistance"] = distance;
                }
                if (!scatterExtension.empty()) {
                    auto& scatter = material["extensions"][scatterExtension];
                    scatter = { { "multiscatterColorFactor", { 0.2, 0.3, 0.4 } },
                                { "scatterAnisotropy", 0.2 } };
                    if (scatterExtension == "KHR_materials_scatter") {
                        scatter["scatterStrengthFactor"] = 1.0;
                    }
                }
                materials.push_back(std::move(material));
            }
        }
    }
    ASSERT_EQ(cases.size(), 18u);
    setMaterialVariants(source, materials);
    ASSERT_TRUE(writeBytes(tmp.path / "Attenuation.gltf", source.dump()));
    auto stage = openAssetStage((tmp.path / "Attenuation.gltf").string());
    ASSERT_TRUE(stage);
    for (int cycle = 0; cycle < 3; ++cycle) {
        SCOPED_TRACE(TfStringPrintf("cycle=%d", cycle));
        UsdData imported;
        ASSERT_TRUE(readLayer(
          ReadLayerOptions{}, *stage->GetRootLayer(), imported, "volumeAttenuationMapping"));
        ASSERT_EQ(imported.openPbrMaterials.size(), cases.size());
        const auto output = tmp.path / ("AttenuationExport" + std::to_string(cycle) + ".gltf");
        ASSERT_TRUE(stage->Export(output.string()));
        const auto gltf = parseExportedGltf(output.string());
        ASSERT_EQ(gltf.at("materials").size(), cases.size());
        for (const auto& testCase : cases) {
            SCOPED_TRACE(TfStringPrintf("%s colored=%d distance=%g scatter=%s",
                                        testCase.name.c_str(),
                                        testCase.colored,
                                        testCase.distance,
                                        testCase.scatterExtension.c_str()));
            const bool attenuating = testCase.colored && testCase.distance > 0.0;
            const GfVec3f attenuationColor =
              testCase.colored ? GfVec3f(0.5f, 0.7f, 0.9f) : GfVec3f(1.0f);
            const float expectedDepth =
              attenuating
                ? static_cast<float>(std::min(
                    testCase.distance, static_cast<double>(std::numeric_limits<float>::max())))
                : 0.0f;
            const auto* material = findMaterial(imported, testCase.name);
            ASSERT_NE(material, nullptr);
            const auto& m = *material;
            float depth = -1.0f;
            GfVec3f transmissionColor, scatterColor;
            ASSERT_TRUE(getInputValue(m.transmission_depth, &depth));
            EXPECT_TRUE(std::isfinite(depth));
            EXPECT_NEAR(depth, expectedDepth, std::max(1e-6f, expectedDepth * 1e-5f));
            ASSERT_TRUE(getInputValue(m.transmission_color, &transmissionColor));
            ASSERT_TRUE(sampleScatterColor(imported, m.transmission_scatter, &scatterColor));
            for (int c = 0; c < 3; ++c) {
                EXPECT_NEAR(
                  transmissionColor[c], attenuating ? attenuationColor[c] : baseColor[c], 1e-5f);
                const float expectedScatter =
                  attenuating && !testCase.scatterExtension.empty()
                    ? multiscatterToSingleScatter(0.2f + 0.1f * c, 0.2f) *
                        -std::log(attenuationColor[c])
                    : 0.0f;
                EXPECT_NEAR(scatterColor[c], expectedScatter, 1e-5f);
            }
            float coatWeight = 0.0f;
            if (!m.coat_weight.isEmpty()) {
                ASSERT_TRUE(getInputValue(m.coat_weight, &coatWeight));
            }
            EXPECT_NEAR(coatWeight, attenuating ? 0.9f : 0.0f, 1e-6f);
            if (attenuating) {
                GfVec3f coatColor;
                ASSERT_TRUE(getInputValue(m.coat_color, &coatColor));
                for (int c = 0; c < 3; ++c) {
                    EXPECT_NEAR(coatColor[c], baseColor[c], 1e-5f);
                }
            }
            const auto* exportedMaterial = findMaterial(gltf, testCase.name);
            ASSERT_NE(exportedMaterial, nullptr);
            const auto& extensions = exportedMaterial->at("extensions");
            const auto& exportedVolume = extensions.at("KHR_materials_volume");
            EXPECT_FALSE(extensions.contains("KHR_materials_diffuse_transmission"));
            EXPECT_FALSE(extensions.contains("KHR_materials_volume_scatter"));
            EXPECT_FALSE(extensions.contains("KHR_materials_coat"));
            EXPECT_FALSE(extensions.contains("KHR_materials_clearcoat"));
            const auto& exportedTint =
              exportedMaterial->at("pbrMetallicRoughness").at("baseColorFactor");
            for (int c = 0; c < 3; ++c) {
                EXPECT_NEAR(exportedTint.at(c).get<float>(), baseColor[c], 1e-5f);
            }
            if (exportedVolume.contains("attenuationDistance")) {
                ASSERT_TRUE(exportedVolume.at("attenuationDistance").is_number());
                EXPECT_TRUE(std::isfinite(exportedVolume.at("attenuationDistance").get<double>()));
            }
            if (exportedVolume.contains("attenuationColor")) {
                for (const auto& channel : exportedVolume.at("attenuationColor")) {
                    ASSERT_TRUE(channel.is_number());
                    EXPECT_TRUE(std::isfinite(channel.get<double>()));
                }
            }
            if (!attenuating) {
                EXPECT_FALSE(exportedVolume.contains("attenuationDistance"));
            }
        }
        stage = openAssetStage(output.string());
        ASSERT_TRUE(stage);
    }
}

TEST(GlTFSanityTests, VolumeSurfaceTintPreservesEditedAndOriginalCoats)
{
    using namespace adobe::usd;
    if (!isNativeOpenPbrProcessingEnabled()) {
        GTEST_SKIP() << "Coat round trips require native OpenPBR processing";
    }
    struct Edit
    {
        std::string input;
        SdfValueTypeName type;
        VtValue value;
    };
    const std::vector<Edit> edits = {
        { "", {}, {} },
        { "coat_color", SdfValueTypeNames->Color3f, VtValue(GfVec3f(0.6f, 0.7f, 0.8f)) },
        { "coat_weight", SdfValueTypeNames->Float, VtValue(0.4f) },
        { "coat_weight", SdfValueTypeNames->Float, VtValue(0.0f) },
        { "coat_roughness", SdfValueTypeNames->Float, VtValue(0.2f) },
        { "coat_roughness_anisotropy", SdfValueTypeNames->Float, VtValue(0.3f) },
        { "coat_ior", SdfValueTypeNames->Float, VtValue(1.7f) },
        { "coat_darkening", SdfValueTypeNames->Float, VtValue(0.5f) },
        { "transmission_weight", SdfValueTypeNames->Float, VtValue(0.0001f) }
    };
    struct CoatCase
    {
        std::string name;
        bool originalCoat;
        Edit edit;
    };
    std::vector<CoatCase> cases;
    std::vector<nlohmann::json> materials;
    ScopedTempDir tmp("usdff_volume_coat_");
    ASSERT_FALSE(tmp.path.empty());
    auto source = parseExportedGltf(assetDir + "TransmissionVolumetric.gltf");
    ASSERT_FALSE(source.is_null());
    std::filesystem::copy_file(std::filesystem::path(assetDir) / "Cube.bin", tmp.path / "Cube.bin");
    const auto prototype = source.at("materials").at(0);
    source["extensionsUsed"].push_back("KHR_materials_coat");
    for (bool originalCoat : { false, true }) {
        for (const auto& edit : edits) {
            const std::string name = "Coat_" + std::to_string(cases.size());
            cases.push_back({ name, originalCoat, edit });
            auto material = prototype;
            material["name"] = name;
            auto& extensions = material["extensions"];
            extensions["KHR_materials_volume"]["attenuationColor"] = { 0.5, 0.7, 0.9 };
            if (originalCoat) {
                extensions["KHR_materials_coat"] = { { "coatFactor", 0.4 },
                                                     { "coatColorFactor", { 0.7, 0.8, 0.9 } },
                                                     { "coatRoughnessFactor", 0.25 },
                                                     { "coatIor", 1.6 },
                                                     { "coatDarkeningFactor", 0.0 } };
            }
            materials.push_back(std::move(material));
        }
    }
    ASSERT_EQ(cases.size(), 18u);
    setMaterialVariants(source, materials);
    ASSERT_TRUE(writeBytes(tmp.path / "Coated.gltf", source.dump()));
    auto stage = openAssetStage((tmp.path / "Coated.gltf").string());
    ASSERT_TRUE(stage);
    for (const auto& testCase : cases) {
        const auto& edit = testCase.edit;
        SCOPED_TRACE(TfStringPrintf("%s originalCoat=%d edit=%s",
                                    testCase.name.c_str(),
                                    testCase.originalCoat,
                                    edit.input.c_str()));
        auto shader =
          UsdShadeShader(getOpenPbrSurfacePrim(stage, "/Coated/Materials/" + testCase.name));
        ASSERT_TRUE(shader);
        if (!edit.input.empty()) {
            auto input = shader.CreateInput(TfToken(edit.input), edit.type);
            ASSERT_TRUE(input.DisconnectSource());
            ASSERT_TRUE(input.Set(edit.value));
            VtValue editedValue;
            ASSERT_TRUE(getShaderInput(shader.GetPrim(), edit.input.c_str(), &editedValue));
            ASSERT_EQ(editedValue, edit.value);
        }
    }
    const auto usdFile = tmp.path / "Saved.usda";
    ASSERT_TRUE(stage->Export(usdFile.string()));
    stage = UsdStage::Open(usdFile.string());
    ASSERT_TRUE(stage);
    UsdData baseline;
    ASSERT_TRUE(readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), baseline, "coatBaseline"));
    ASSERT_EQ(baseline.openPbrMaterials.size(), cases.size());
    for (const auto& testCase : cases) {
        SCOPED_TRACE(testCase.name);
        const auto* material = findMaterial(baseline, testCase.name);
        ASSERT_NE(material, nullptr);
        EXPECT_EQ(material->clearcoatModelsTransmissionTint, !testCase.originalCoat);
    }
    for (int cycle = 0; cycle < 3; ++cycle) {
        SCOPED_TRACE(TfStringPrintf("cycle=%d", cycle));
        const auto output = tmp.path / ("CoatExport" + std::to_string(cycle) + ".gltf");
        ASSERT_TRUE(stage->Export(output.string()));
        const auto gltf = parseExportedGltf(output.string());
        ASSERT_EQ(gltf.at("materials").size(), cases.size());
        stage = openAssetStage(output.string());
        ASSERT_TRUE(stage);
        UsdData imported;
        ASSERT_TRUE(
          readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), imported, "coatRoundTrip"));
        ASSERT_EQ(imported.openPbrMaterials.size(), cases.size());
        for (const auto& testCase : cases) {
            const auto& edit = testCase.edit;
            SCOPED_TRACE(TfStringPrintf("%s originalCoat=%d edit=%s",
                                        testCase.name.c_str(),
                                        testCase.originalCoat,
                                        edit.input.c_str()));
            const bool disabledCoat = edit.input == "coat_weight" && edit.value == VtValue(0.0f);
            const bool retainCoat = testCase.originalCoat || !edit.input.empty();
            const auto* exportedMaterial = findMaterial(gltf, testCase.name);
            ASSERT_NE(exportedMaterial, nullptr);
            const auto& material = *exportedMaterial;
            const auto& exportedExtensions = material.at("extensions");
            EXPECT_EQ(exportedExtensions.contains("KHR_materials_coat") ||
                        exportedExtensions.contains("KHR_materials_clearcoat"),
                      retainCoat);
            if (retainCoat || disabledCoat) {
                const auto& pbr = material.at("pbrMetallicRoughness");
                if (pbr.contains("baseColorFactor")) {
                    for (int c = 0; c < 3; ++c) {
                        EXPECT_EQ(pbr.at("baseColorFactor").at(c).get<float>(), 1.0f);
                    }
                }
                EXPECT_FALSE(pbr.contains("baseColorTexture"));
            }
            const auto* actualMaterial = findMaterial(imported, testCase.name);
            const auto* expectedMaterial = findMaterial(baseline, testCase.name);
            ASSERT_NE(actualMaterial, nullptr);
            ASSERT_NE(expectedMaterial, nullptr);
            const auto& actual = *actualMaterial;
            const auto& expected = *expectedMaterial;
            if (disabledCoat) {
                float coatWeight = 0.0f;
                if (!actual.coat_weight.isEmpty()) {
                    ASSERT_TRUE(getInputValue(actual.coat_weight, &coatWeight));
                }
                EXPECT_EQ(coatWeight, 0.0f);
                EXPECT_FALSE(actual.clearcoatModelsTransmissionTint);
                continue;
            }
            GfVec3f actualColor, expectedColor;
            ASSERT_TRUE(getInputValue(actual.coat_color, &actualColor));
            ASSERT_TRUE(getInputValue(expected.coat_color, &expectedColor));
            for (int c = 0; c < 3; ++c) {
                EXPECT_NEAR(actualColor[c], expectedColor[c], 1e-5f);
            }
            for (auto member : { &OpenPbrMaterial::coat_weight,
                                 &OpenPbrMaterial::coat_roughness,
                                 &OpenPbrMaterial::coat_roughness_anisotropy,
                                 &OpenPbrMaterial::coat_ior,
                                 &OpenPbrMaterial::coat_darkening,
                                 &OpenPbrMaterial::transmission_weight }) {
                float expectedValue = 0.0f, actualValue = 0.0f;
                if (!(expected.*member).isEmpty()) {
                    ASSERT_TRUE(getInputValue(expected.*member, &expectedValue));
                }
                if (!(actual.*member).isEmpty()) {
                    ASSERT_TRUE(getInputValue(actual.*member, &actualValue));
                }
                EXPECT_NEAR(actualValue, expectedValue, 1e-5f);
            }
        }
    }
}

TEST(GlTFSanityTests, AuthoredCoatNonAbsorbingVolumePreservesPartialTransmissionTint)
{
    using namespace adobe::usd;
    if (!isNativeOpenPbrProcessingEnabled()) {
        GTEST_SKIP() << "Coat export requires native OpenPBR processing";
    }
    const GfVec3f baseColor(0.8f, 0.1f, 0.1f);
    const std::vector<float> weights{ 0.0f, 64.0f / 255.0f, 128.0f / 255.0f, 1.0f };
    for (int colorCase = 0; colorCase < 3; ++colorCase) {
        const bool absorbing = colorCase == 2;
        for (bool texturedWeight : { false, true }) {
            SCOPED_TRACE(
              TfStringPrintf("colorCase=%d texturedWeight=%d", colorCase, texturedWeight));
            ScopedTempDir tmp("usdff_authored_volume_coat_");
            ASSERT_FALSE(tmp.path.empty());
            auto stage = UsdStage::CreateInMemory();
            auto mesh = UsdGeomMesh::Define(stage, SdfPath("/Mesh"));
            mesh.CreatePointsAttr(VtValue(
              VtVec3fArray{ { 0.0f, 0.0f, 0.0f }, { 1.0f, 0.0f, 0.0f }, { 0.0f, 1.0f, 0.0f } }));
            mesh.CreateFaceVertexCountsAttr(VtValue(VtIntArray{ 3 }));
            mesh.CreateFaceVertexIndicesAttr(VtValue(VtIntArray{ 0, 1, 2 }));
            UsdGeomPrimvarsAPI(mesh)
              .CreatePrimvar(TfToken("st"), SdfValueTypeNames->TexCoord2fArray, TfToken("vertex"))
              .Set(VtVec2fArray{ { 0.0f, 0.0f }, { 1.0f, 0.0f }, { 0.0f, 1.0f } });
            auto material = UsdShadeMaterial::Define(stage, SdfPath("/Material"));
            auto shader = UsdShadeShader::Define(stage, SdfPath("/Material/Surface"));
            shader.CreateIdAttr(VtValue(MtlXTokens->ND_open_pbr_surface_surfaceshader));
            shader.CreateInput(TfToken("base_color"), SdfValueTypeNames->Color3f).Set(baseColor);
            shader.CreateInput(TfToken("geometry_thin_walled"), SdfValueTypeNames->Bool).Set(false);
            shader.CreateInput(TfToken("volumeThickness"), SdfValueTypeNames->Float).Set(1.0f);
            shader.CreateInput(TfToken("transmission_depth"), SdfValueTypeNames->Float).Set(1.0f);
            if (colorCase != 0) {
                shader.CreateInput(TfToken("transmission_color"), SdfValueTypeNames->Color3f)
                  .Set(absorbing ? GfVec3f(0.5f, 0.7f, 0.9f) : GfVec3f(1.0f));
            }
            shader.CreateInput(TfToken("coat_weight"), SdfValueTypeNames->Float).Set(1.0f);
            shader.CreateInput(TfToken("coat_color"), SdfValueTypeNames->Color3f)
              .Set(GfVec3f(0.7f, 0.8f, 0.9f));
            auto weight =
              shader.CreateInput(TfToken("transmission_weight"), SdfValueTypeNames->Float);
            if (texturedWeight) {
                Image image;
                ASSERT_TRUE(image.allocate(4, 1, 4));
                for (size_t p = 0; p < weights.size(); ++p) {
                    for (int c = 0; c < 3; ++c) {
                        image.pixels[p * 4 + c] = 0.1f * (c + 1);
                    }
                    image.pixels[p * 4 + 3] = weights[p];
                }
                ImageAsset asset;
                asset.format = ImageFormatPng;
                ASSERT_TRUE(image.write(asset));
                ASSERT_TRUE(writeBytes(tmp.path / "weights.png",
                                       std::string(asset.image.begin(), asset.image.end())));
                auto texcoord = UsdShadeShader::Define(stage, SdfPath("/Material/Texcoord"));
                texcoord.CreateIdAttr(VtValue(MtlXTokens->ND_texcoord_vector2));
                texcoord.CreateInput(TfToken("index"), SdfValueTypeNames->Int).Set(0);
                auto texture = UsdShadeShader::Define(stage, SdfPath("/Material/Weight"));
                texture.CreateIdAttr(VtValue(MtlXTokens->ND_UsdUVTexture_23));
                texture.CreateInput(TfToken("st"), SdfValueTypeNames->Float2)
                  .ConnectToSource(
                    texcoord.CreateOutput(TfToken("out"), SdfValueTypeNames->Float2));
                texture.CreateInput(TfToken("file"), SdfValueTypeNames->Asset)
                  .Set(SdfAssetPath((tmp.path / "weights.png").string()));
                weight.ConnectToSource(
                  texture.CreateOutput(TfToken("a"), SdfValueTypeNames->Float));
            } else {
                weight.Set(0.3f);
            }
            material.CreateSurfaceOutput(TfToken("mtlx"))
              .ConnectToSource(shader.CreateOutput(TfToken("out"), SdfValueTypeNames->Token));
            UsdShadeMaterialBindingAPI::Apply(mesh.GetPrim()).Bind(material);
            UsdData baseline;
            ASSERT_TRUE(
              readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), baseline, "authoredCoat"));
            ASSERT_EQ(baseline.openPbrMaterials.size(), 1);
            EXPECT_FALSE(baseline.openPbrMaterials[0].clearcoatModelsTransmissionTint);

            const auto output = tmp.path / "Export.gltf";
            ASSERT_TRUE(stage->Export(output.string(), "", { { "embedImages", "false" } }));
            const auto gltf = parseExportedGltf(output.string());
            const auto& exported = gltf.at("materials").at(0);
            const auto& extensions = exported.at("extensions");
            EXPECT_TRUE(extensions.contains("KHR_materials_coat") ||
                        extensions.contains("KHR_materials_clearcoat"));
            const auto& pbr = exported.at("pbrMetallicRoughness");
            const auto factor = pbr.value("baseColorFactor", nlohmann::json::array({ 1, 1, 1, 1 }));
            EXPECT_EQ(pbr.contains("baseColorTexture"), texturedWeight && !absorbing);
            Image image;
            if (pbr.contains("baseColorTexture")) {
                ASSERT_TRUE(readScatterTexture(gltf, tmp.path, pbr.at("baseColorTexture"), image));
                ASSERT_EQ(image.width, 4);
                ASSERT_EQ(image.height, 1);
                ASSERT_GE(image.channels, 3);
            }
            for (size_t p = 0; p < (texturedWeight ? weights.size() : 1); ++p) {
                const float transmission = texturedWeight ? weights[p] : 0.3f;
                const GfVec3f expected =
                  absorbing ? GfVec3f(1.0f)
                            : baseColor * (1.0f - transmission) + GfVec3f(transmission);
                for (int c = 0; c < 3; ++c) {
                    const float actual = factor.at(c).get<float>() *
                                         (pbr.contains("baseColorTexture")
                                            ? srgbToLinear(image.pixels[p * image.channels + c])
                                            : 1.0f);
                    EXPECT_NEAR(
                      linearToSRGB(actual) * 255.0f, linearToSRGB(expected[c]) * 255.0f, 0.5f);
                }
            }
        }
    }
}

TEST(GlTFSanityTests, VolumeSurfaceTintTexturesRoundTripWithoutCoat)
{
    using namespace adobe::usd;
    if (!isNativeOpenPbrProcessingEnabled()) {
        GTEST_SKIP() << "Tint round trips require native OpenPBR processing";
    }
    ScopedTempDir tmp("usdff_volume_tint_textures_");
    ASSERT_FALSE(tmp.path.empty());
    auto source = parseExportedGltf(assetDir + "TransmissionVolumetric.gltf");
    ASSERT_FALSE(source.is_null());
    std::filesystem::copy_file(std::filesystem::path(assetDir) / "Cube.bin", tmp.path / "Cube.bin");
    Image pixels;
    ASSERT_TRUE(pixels.allocate(4, 1, 3));
    pixels.pixels = { 0.0f, 0.3f, 0.9f, 0.25f, 0.6f, 0.8f, 0.5f, 0.8f, 0.4f, 1.0f, 0.2f, 0.1f };
    ImageAsset asset;
    asset.format = ImageFormatPng;
    ASSERT_TRUE(pixels.write(asset));
    ASSERT_TRUE(
      writeBytes(tmp.path / "tint.png", std::string(asset.image.begin(), asset.image.end())));
    source["images"] = { { { "uri", "tint.png" } } };
    source["textures"] = { { { "source", 0 } } };
    const nlohmann::json textureInfo = {
        { "index", 0 },
        { "extensions",
          { { "KHR_texture_transform",
              { { "offset", { 0.2, 0.3 } }, { "scale", { 0.5, 0.75 } }, { "rotation", 0.4 } } } } }
    };
    auto& material = source["materials"][0];
    material["pbrMetallicRoughness"]["baseColorTexture"] = textureInfo;
    material["normalTexture"] = { { "index", 0 }, { "scale", 0.6 } };
    material["extensions"]["KHR_materials_transmission"]["transmissionTexture"] = textureInfo;
    material["extensions"]["KHR_materials_volume"]["attenuationColor"] = { 0.5, 0.7, 0.9 };
    source["extensionsUsed"].push_back("KHR_texture_transform");
    ASSERT_TRUE(writeBytes(tmp.path / "TintTextures.gltf", source.dump()));
    auto stage = openAssetStage((tmp.path / "TintTextures.gltf").string());
    ASSERT_TRUE(stage);
    UsdData baseline;
    ASSERT_TRUE(
      readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), baseline, "textureTintBaseline"));
    ASSERT_EQ(baseline.openPbrMaterials.size(), 1);
    for (int cycle = 0; cycle < 3; ++cycle) {
        SCOPED_TRACE(TfStringPrintf("cycle=%d", cycle));
        const auto usdFile = tmp.path / ("Saved" + std::to_string(cycle) + ".usda");
        ASSERT_TRUE(stage->Export(usdFile.string()));
        stage = UsdStage::Open(usdFile.string());
        ASSERT_TRUE(stage);
        const auto output = tmp.path / ("TintExport" + std::to_string(cycle) + ".gltf");
        ASSERT_TRUE(stage->Export(output.string()));
        const auto gltf = parseExportedGltf(output.string());
        const auto& exported = gltf.at("materials").at(0);
        EXPECT_FALSE(exported.at("extensions").contains("KHR_materials_coat"));
        EXPECT_FALSE(exported.at("extensions").contains("KHR_materials_clearcoat"));
        EXPECT_TRUE(exported.at("pbrMetallicRoughness").contains("baseColorTexture"));
        stage = openAssetStage(output.string());
        ASSERT_TRUE(stage);
        UsdData imported;
        ASSERT_TRUE(
          readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), imported, "textureTintRoundTrip"));
        ASSERT_EQ(imported.openPbrMaterials.size(), 1);
        const auto& actual = imported.openPbrMaterials[0];
        const auto& expected = baseline.openPbrMaterials[0];
        EXPECT_TRUE(actual.clearcoatModelsTransmissionTint);
        EXPECT_EQ(actual.base_color.uvIndex, expected.base_color.uvIndex);
        EXPECT_NEAR(actual.base_color.uvRotation, expected.base_color.uvRotation, 1e-5f);
        EXPECT_TRUE(GfIsClose(actual.base_color.uvScale, expected.base_color.uvScale, 1e-5));
        EXPECT_TRUE(
          GfIsClose(actual.base_color.uvTranslation, expected.base_color.uvTranslation, 1e-5));
        for (size_t p = 0; p < 4; ++p) {
            GfVec3f actualTint, expectedTint;
            ASSERT_TRUE(sampleScatterColor(imported, actual.coat_color, &actualTint, p));
            ASSERT_TRUE(sampleScatterColor(baseline, expected.coat_color, &expectedTint, p));
            for (int c = 0; c < 3; ++c) {
                EXPECT_NEAR(actualTint[c], expectedTint[c], 1e-5f);
            }
        }
        Image weightImage;
        ASSERT_GE(actual.transmission_weight.image, 0);
        ASSERT_TRUE(weightImage.read(imported.images[actual.transmission_weight.image]));
        const int channel = token2Channel(actual.transmission_weight.channel);
        ASSERT_GE(channel, 0);
        ASSERT_LT(channel, weightImage.channels);
        for (size_t p = 0; p < 4; ++p) {
            EXPECT_NEAR(weightImage.pixels[p * weightImage.channels + channel] *
                            actual.transmission_weight.scale[channel] +
                          actual.transmission_weight.bias[channel],
                        std::round(pixels.pixels[3 * p] * 255.0f) / 255.0f * 0.9f,
                        1e-5f);
        }
    }
}

TEST(GlTFSanityTests, LegacyDiffuseTransmissionVolumeAndCoatRoundTrip)
{
    using namespace adobe::usd;
    if (!isNativeOpenPbrProcessingEnabled()) {
        GTEST_SKIP() << "Volume round trips require native OpenPBR processing";
    }
    const GfVec3f attenuationColor(0.5f, 0.7f, 0.9f);
    struct VolumeCase
    {
        std::string name;
        std::string coatExtension;
        bool scattering;
        float transmission;
        bool thicknessTexture;
        GfVec3f expectedCoatColor;
        float expectedCoatWeight = 0.0f;
    };
    std::vector<VolumeCase> cases;
    std::vector<nlohmann::json> materials;
    ScopedTempDir tmp("usdff_legacy_diffuse_volume_");
    ASSERT_FALSE(tmp.path.empty());
    auto source = parseExportedGltf(assetDir + "TransmissionVolumetric.gltf");
    ASSERT_FALSE(source.is_null());
    std::filesystem::copy_file(std::filesystem::path(assetDir) / "Cube.bin", tmp.path / "Cube.bin");
    const auto prototype = source.at("materials").at(0);
    source["extensionsUsed"] = { "KHR_materials_diffuse_transmission",
                                 "KHR_materials_volume",
                                 "KHR_materials_transmission",
                                 "KHR_materials_clearcoat",
                                 "KHR_materials_coat",
                                 "KHR_materials_volume_scatter" };
    Image thicknessImage;
    ASSERT_TRUE(thicknessImage.allocate(2, 1, 3));
    thicknessImage.pixels = { 0.1f, 0.25f, 0.9f, 0.9f, 0.75f, 0.1f };
    ImageAsset thicknessAsset;
    thicknessAsset.format = ImageFormatPng;
    ASSERT_TRUE(thicknessImage.write(thicknessAsset));
    ASSERT_TRUE(writeBytes(tmp.path / "thickness.png",
                           std::string(thicknessAsset.image.begin(), thicknessAsset.image.end())));
    source["images"] = { { { "uri", "thickness.png" } } };
    source["textures"] = { { { "source", 0 } } };
    for (const std::string& coatExtension : { std::string(),
                                              std::string("KHR_materials_clearcoat"),
                                              std::string("KHR_materials_coat") }) {
        for (bool scattering : { false, true }) {
            for (float transmission : { 0.0f, 0.2f }) {
                for (bool thicknessTexture : { false, true }) {
                    const std::string name = "LegacyVolume_" + std::to_string(cases.size());
                    cases.push_back(
                      { name, coatExtension, scattering, transmission, thicknessTexture, {} });
                    auto material = prototype;
                    material["name"] = name;
                    auto& extensions = material["extensions"];
                    extensions.erase("KHR_materials_transmission");
                    extensions["KHR_materials_diffuse_transmission"] = {
                        { "diffuseTransmissionFactor", 0.7 },
                        { "diffuseTransmissionColorFactor", { 0.6, 0.8, 0.9 } }
                    };
                    extensions["KHR_materials_volume"] = {
                        { "thicknessFactor", 0.8 },
                        { "attenuationDistance", 2.0 },
                        { "attenuationColor",
                          { attenuationColor[0], attenuationColor[1], attenuationColor[2] } }
                    };
                    if (transmission > 0.0f) {
                        extensions["KHR_materials_transmission"] = { { "transmissionFactor",
                                                                       transmission } };
                    }
                    if (!coatExtension.empty()) {
                        const bool advanced = coatExtension == "KHR_materials_coat";
                        extensions[coatExtension] =
                          advanced ? nlohmann::json{ { "coatFactor", 0.4 },
                                                     { "coatColorFactor", { 0.7, 0.8, 0.9 } },
                                                     { "coatRoughnessFactor", 0.25 },
                                                     { "coatDarkeningFactor", 0.0 } }
                                   : nlohmann::json{ { "clearcoatFactor", 0.4 },
                                                     { "clearcoatRoughnessFactor", 0.25 } };
                    }
                    if (scattering) {
                        extensions["KHR_materials_volume_scatter"] = {
                            { "multiscatterColorFactor", { 0.3, 0.4, 0.5 } },
                            { "scatterAnisotropy", 0.2 }
                        };
                    }
                    if (thicknessTexture) {
                        extensions["KHR_materials_volume"]["thicknessTexture"] = { { "index", 0 } };
                    }
                    materials.push_back(std::move(material));
                }
            }
        }
    }
    ASSERT_EQ(cases.size(), 24u);
    setMaterialVariants(source, materials);
    ASSERT_TRUE(writeBytes(tmp.path / "LegacyVolume.gltf", source.dump()));
    auto stage = openAssetStage((tmp.path / "LegacyVolume.gltf").string());
    ASSERT_TRUE(stage);
    for (int cycle = 0; cycle < 3; ++cycle) {
        SCOPED_TRACE(TfStringPrintf("cycle=%d", cycle));
        UsdData imported;
        ASSERT_TRUE(readLayer(
          ReadLayerOptions{}, *stage->GetRootLayer(), imported, "legacyDiffuseVolumeRoundTrip"));
        ASSERT_EQ(imported.openPbrMaterials.size(), cases.size());
        const auto output = tmp.path / ("LegacyVolumeExport" + std::to_string(cycle) + ".gltf");
        ASSERT_TRUE(stage->Export(output.string(), "", { { "embedImages", "false" } }));
        const auto gltf = parseExportedGltf(output.string());
        ASSERT_EQ(gltf.at("materials").size(), cases.size());
        for (auto& testCase : cases) {
            SCOPED_TRACE(TfStringPrintf("%s coat=%s scattering=%d transmission=%g texture=%d",
                                        testCase.name.c_str(),
                                        testCase.coatExtension.c_str(),
                                        testCase.scattering,
                                        testCase.transmission,
                                        testCase.thicknessTexture));
            const bool thicknessTexture = testCase.thicknessTexture;
            const float transmission = testCase.transmission;
            const bool scattering = testCase.scattering;
            const auto* material = findMaterial(imported, testCase.name);
            ASSERT_NE(material, nullptr);
            const auto& m = *material;
            ASSERT_TRUE(m.geometry_thin_walled.value.IsHolding<bool>());
            EXPECT_FALSE(m.geometry_thin_walled.value.Get<bool>());
            if (thicknessTexture) {
                EXPECT_GE(m.volumeThickness.image, 0);
            } else {
                float thickness = 0.0f;
                EXPECT_TRUE(getInputValue(m.volumeThickness, &thickness));
                EXPECT_NEAR(thickness, 0.8f, 1e-6f);
            }
            GfVec3f coatColor;
            float coatWeight = 0.0f;
            ASSERT_TRUE(getInputValue(m.coat_color, &coatColor));
            ASSERT_TRUE(getInputValue(m.coat_weight, &coatWeight));
            if (cycle == 0) {
                testCase.expectedCoatColor = coatColor;
                testCase.expectedCoatWeight = coatWeight;
            }
            EXPECT_NEAR(coatWeight, testCase.expectedCoatWeight, 1e-5f);
            for (int c = 0; c < 3; ++c) {
                EXPECT_NEAR(coatColor[c], testCase.expectedCoatColor[c], 1e-5f);
            }
            if (cycle > 0) {
                float weight = 0.0f;
                ASSERT_TRUE(getInputValue(m.transmission_weight, &weight));
                EXPECT_NEAR(weight, 0.7f + transmission * 0.3f, 1e-5f);
                // Current volumetric scatter uses the transmission slab, not an
                // active thin-walled subsurface slab with a black diffuse tint.
                if (!m.subsurface_weight.isEmpty()) {
                    ASSERT_TRUE(getInputValue(m.subsurface_weight, &weight));
                    EXPECT_EQ(weight, 0.0f);
                }
            }
            const auto* exportedMaterial = findMaterial(gltf, testCase.name);
            ASSERT_NE(exportedMaterial, nullptr);
            const auto& exported = *exportedMaterial;
            const auto& exportedExtensions = exported.at("extensions");
            EXPECT_FALSE(exportedExtensions.contains("KHR_materials_diffuse_transmission"));
            EXPECT_FALSE(exportedExtensions.contains("KHR_materials_volume_scatter"));
            ASSERT_TRUE(exportedExtensions.contains("KHR_materials_volume"));
            const auto& volume = exportedExtensions.at("KHR_materials_volume");
            EXPECT_NEAR(volume.value("thicknessFactor", 0.0f), 0.8f, 1e-6f);
            if (thicknessTexture) {
                ASSERT_TRUE(volume.contains("thicknessTexture"));
                Image image;
                ASSERT_TRUE(
                  readScatterTexture(gltf, tmp.path, volume.at("thicknessTexture"), image));
                ASSERT_EQ(image.width, 2);
                ASSERT_GE(image.channels, 2);
                EXPECT_NEAR(image.pixels[1], 64.0f / 255.0f, 1e-6f);
                EXPECT_NEAR(image.pixels[image.channels + 1], 191.0f / 255.0f, 1e-6f);
            }
            const float distance = volume.at("attenuationDistance").get<float>();
            ASSERT_GT(distance, 0.0f);
            for (int c = 0; c < 3; ++c) {
                EXPECT_NEAR(-std::log(volume.at("attenuationColor").at(c).get<float>()) / distance,
                            -std::log(attenuationColor[c]) / 2.0f,
                            1e-5f);
            }
            ASSERT_TRUE(exportedExtensions.contains("KHR_materials_coat"));
            const auto& pbr = exported.at("pbrMetallicRoughness");
            if (pbr.contains("baseColorFactor")) {
                for (int c = 0; c < 3; ++c) {
                    EXPECT_EQ(pbr.at("baseColorFactor").at(c).get<float>(), 1.0f);
                }
            }
            if (scattering) {
                ASSERT_TRUE(exportedExtensions.contains("KHR_materials_scatter"));
            }
            if (exportedExtensions.contains("KHR_materials_scatter")) {
                const auto& scatter = exportedExtensions.at("KHR_materials_scatter");
                EXPECT_EQ(scatter.value("scatterStrengthFactor", 0.0f), 1.0f);
                for (int c = 0; c < 3; ++c) {
                    // Legacy diffuse volumes use unit forward anisotropy. The
                    // single-scatter float representation is ill-conditioned there;
                    // require the recovered color to stay within half an sRGB byte.
                    EXPECT_NEAR(
                      linearToSRGB(scatter.at("multiscatterColorFactor").at(c).get<float>()) *
                        255.0f,
                      linearToSRGB(scattering ? 0.3f + 0.1f * c : 0.0f) * 255.0f,
                      0.5f);
                }
            }
        }
        stage = openAssetStage(output.string());
        ASSERT_TRUE(stage);
    }
}

TEST(GlTFSanityTests, DiffuseTransmissionVolumeTintRoundTrip)
{
    using namespace adobe::usd;
    if (!isNativeOpenPbrProcessingEnabled()) {
        GTEST_SKIP() << "Volume round trips require native OpenPBR processing";
    }
    struct VolumeCase
    {
        bool texturedTint;
        bool absorbing;
    };
    for (const auto& testCase :
         { VolumeCase{ false, true }, VolumeCase{ false, false }, VolumeCase{ true, false } }) {
        const bool texturedTint = testCase.texturedTint;
        const bool absorbing = testCase.absorbing;
        const GfVec3f baseColor(absorbing ? srgbToLinear(188.0f / 255.0f) : 0.5000001192092896f);
        const float weightFactor = absorbing ? 0.8f : 1.0f;
        const std::vector<float> weights{ 0.0f, 64.0f / 255.0f, 128.0f / 255.0f, 1.0f };
        for (bool weightTexture : { false, true }) {
            SCOPED_TRACE(TfStringPrintf("weightTexture=%d texturedTint=%d absorbing=%d",
                                        weightTexture,
                                        texturedTint,
                                        absorbing));
            const auto expectedExportColor = [&](size_t pixel) {
                const float weight = weightFactor * (weightTexture ? weights[pixel] : 1.0f);
                return baseColor * (1.0f - weight) + GfVec3f(weight);
            };
            ScopedTempDir tmp("usdff_diffuse_volume_base_color_");
            ASSERT_FALSE(tmp.path.empty());
            auto source = parseExportedGltf(assetDir + "TransmissionVolumetric.gltf");
            ASSERT_FALSE(source.is_null());
            std::filesystem::copy_file(std::filesystem::path(assetDir) / "Cube.bin",
                                       tmp.path / "Cube.bin");
            auto& material = source["materials"][0];
            material["pbrMetallicRoughness"]["metallicFactor"] = 0.0;
            material["pbrMetallicRoughness"]["roughnessFactor"] = 0.4000000059604645;
            material["pbrMetallicRoughness"]["baseColorFactor"] = {
                baseColor[0], baseColor[1], baseColor[2], 1.0f
            };
            auto& extensions = material["extensions"];
            extensions.erase("KHR_materials_transmission");
            extensions["KHR_materials_diffuse_transmission"] = { { "diffuseTransmissionFactor",
                                                                   weightFactor } };
            extensions["KHR_materials_volume"]["attenuationColor"] = { 0.5, 0.7, 0.9 };
            if (!absorbing) {
                extensions["KHR_materials_volume"] = { { "attenuationDistance", 1.0 },
                                                       { "thicknessFactor", 0.05000000074505806 } };
            }
            source["extensionsUsed"] = { "KHR_materials_diffuse_transmission",
                                         "KHR_materials_volume" };
            if (weightTexture) {
                Image image;
                ASSERT_TRUE(image.allocate(4, 1, 4));
                for (size_t p = 0; p < weights.size(); ++p) {
                    image.pixels[p * 4] = 0.1f;
                    image.pixels[p * 4 + 1] = 0.2f;
                    image.pixels[p * 4 + 2] = 0.3f;
                    image.pixels[p * 4 + 3] = weights[p];
                }
                ImageAsset asset;
                asset.format = ImageFormatPng;
                ASSERT_TRUE(image.write(asset));
                ASSERT_TRUE(writeBytes(tmp.path / "weights.png",
                                       std::string(asset.image.begin(), asset.image.end())));
                source["images"] = { { { "uri", "weights.png" } } };
                source["textures"] = { { { "source", 0 } } };
                extensions["KHR_materials_diffuse_transmission"]["diffuseTransmissionTexture"] = {
                    { "index", 0 }
                };
            }
            if (texturedTint) {
                Image image;
                ASSERT_TRUE(image.allocate(4, 1, 3));
                for (size_t p = 0; p < weights.size(); ++p) {
                    for (int c = 0; c < 3; ++c) {
                        image.pixels[p * 3 + c] = (32.0f + p * 48.0f + c * 24.0f) / 255.0f;
                    }
                }
                ImageAsset asset;
                asset.format = ImageFormatPng;
                ASSERT_TRUE(image.write(asset));
                ASSERT_TRUE(writeBytes(tmp.path / "tint.png",
                                       std::string(asset.image.begin(), asset.image.end())));
                const size_t index = weightTexture ? 1 : 0;
                source["images"].push_back({ { "uri", "tint.png" } });
                source["textures"].push_back({ { "source", index } });
                extensions["KHR_materials_diffuse_transmission"]
                          ["diffuseTransmissionColorTexture"] = { { "index", index } };
            }
            ASSERT_TRUE(writeBytes(tmp.path / "DiffuseBase.gltf", source.dump()));
            auto stage = openAssetStage((tmp.path / "DiffuseBase.gltf").string());
            ASSERT_TRUE(stage);
            for (int cycle = 0; cycle <= 3; ++cycle) {
                SCOPED_TRACE(TfStringPrintf("cycle=%d", cycle));
                UsdData imported;
                ASSERT_TRUE(readLayer(ReadLayerOptions{},
                                      *stage->GetRootLayer(),
                                      imported,
                                      "diffuseVolumeBaseColorRoundTrip"));
                ASSERT_EQ(imported.openPbrMaterials.size(), 1);
                const auto& m = imported.openPbrMaterials[0];
                if (!absorbing) {
                    if (cycle > 0) {
                        ASSERT_TRUE(m.transmission_depth.value.IsHolding<float>());
                        EXPECT_EQ(m.transmission_depth.value.Get<float>(), 0.0f);
                        for (size_t p = 0; p < (weightTexture ? weights.size() : 1); ++p) {
                            GfVec3f transmissionTint;
                            ASSERT_TRUE(sampleScatterColor(
                              imported, m.transmission_color, &transmissionTint, p));
                            const GfVec3f expected = expectedExportColor(p);
                            for (int c = 0; c < 3; ++c) {
                                EXPECT_NEAR(linearToSRGB(transmissionTint[c]) * 255.0f,
                                            linearToSRGB(expected[c]) * 255.0f,
                                            0.5001f);
                            }
                        }
                    }
                    float thickness = 0.0f;
                    ASSERT_TRUE(getInputValue(m.volumeThickness, &thickness));
                    EXPECT_NEAR(thickness, 0.05f, 1e-6f);
                }
                if (texturedTint) {
                    for (size_t p = 0; p < weights.size(); ++p) {
                        GfVec3f tint;
                        ASSERT_TRUE(sampleScatterColor(imported, m.coat_color, &tint, p));
                        for (int c = 0; c < 3; ++c) {
                            EXPECT_NEAR(tint[c],
                                        srgbToLinear((32.0f + p * 48.0f + c * 24.0f) / 255.0f),
                                        1e-6f);
                        }
                    }
                    if (weightTexture) {
                        ASSERT_GE(m.coat_weight.image, 0);
                        ASSERT_LT(static_cast<size_t>(m.coat_weight.image), imported.images.size());
                        Image image;
                        ASSERT_TRUE(image.read(imported.images[m.coat_weight.image]));
                        ASSERT_EQ(image.width, 4);
                        ASSERT_EQ(image.height, 1);
                        const int channel = token2Channel(m.coat_weight.channel);
                        ASSERT_GE(channel, 0);
                        ASSERT_LT(channel, image.channels);
                        for (size_t p = 0; p < weights.size(); ++p) {
                            EXPECT_NEAR(image.pixels[p * image.channels + channel] *
                                            m.coat_weight.scale[channel] +
                                          m.coat_weight.bias[channel],
                                        weights[p],
                                        1e-6f);
                        }
                    } else {
                        float coatWeight = 0.0f;
                        ASSERT_TRUE(getInputValue(m.coat_weight, &coatWeight));
                        EXPECT_EQ(coatWeight, 1.0f);
                    }
                }
                const auto& weight = cycle == 0 ? m.subsurface_weight : m.transmission_weight;
                if (weightTexture) {
                    ASSERT_GE(weight.image, 0);
                    ASSERT_LT(static_cast<size_t>(weight.image), imported.images.size());
                    Image image;
                    ASSERT_TRUE(image.read(imported.images[weight.image]));
                    ASSERT_EQ(image.width, 4);
                    ASSERT_EQ(image.height, 1);
                    const int channel = token2Channel(weight.channel);
                    ASSERT_GE(channel, 0);
                    ASSERT_LT(channel, image.channels);
                    for (size_t p = 0; p < weights.size(); ++p) {
                        EXPECT_NEAR(image.pixels[p * image.channels + channel] *
                                        weight.scale[channel] +
                                      weight.bias[channel],
                                    weights[p] * weightFactor,
                                    1e-6f);
                    }
                } else {
                    ASSERT_EQ(weight.image, -1);
                    float value = 0.0f;
                    ASSERT_TRUE(getInputValue(weight, &value));
                    EXPECT_NEAR(value, weightFactor, 1e-6f);
                }
                EXPECT_EQ(m.base_color.image >= 0, weightTexture && cycle > 0);
                for (size_t p = 0; p < (weightTexture ? weights.size() : 1); ++p) {
                    GfVec3f color;
                    ASSERT_TRUE(sampleScatterColor(imported, m.base_color, &color, p));
                    const GfVec3f expectedBaseColor =
                      cycle > 0 ? expectedExportColor(p) : baseColor;
                    for (int c = 0; c < 3; ++c) {
                        EXPECT_NEAR(linearToSRGB(color[c]) * 255.0f,
                                    linearToSRGB(expectedBaseColor[c]) * 255.0f,
                                    0.5001f);
                    }
                }
                ASSERT_TRUE(m.geometry_thin_walled.value.IsHolding<bool>());
                EXPECT_FALSE(m.geometry_thin_walled.value.Get<bool>());
                if (cycle == 3) {
                    break;
                }
                const auto output =
                  tmp.path / ("DiffuseBaseExport" + std::to_string(cycle) + ".gltf");
                ASSERT_TRUE(stage->Export(output.string(), "", { { "embedImages", "false" } }));
                const auto gltf = parseExportedGltf(output.string());
                const auto& exported = gltf.at("materials").at(0);
                if (!absorbing) {
                    const auto& volume = exported.at("extensions").at("KHR_materials_volume");
                    EXPECT_NEAR(volume.at("thicknessFactor").get<float>(), 0.05f, 1e-6f);
                    const auto attenuation =
                      volume.value("attenuationColor", std::vector<float>{ 1.0f, 1.0f, 1.0f });
                    ASSERT_EQ(attenuation.size(), 3);
                    for (float channel : attenuation) {
                        EXPECT_EQ(channel, 1.0f);
                    }
                }
                EXPECT_EQ(exported.at("extensions")
                            .at("KHR_materials_transmission")
                            .contains("transmissionTexture"),
                          weightTexture);
                const auto& pbr = exported.at("pbrMetallicRoughness");
                EXPECT_EQ(pbr.contains("baseColorTexture"), weightTexture);
                const auto baseColorFactor =
                  pbr.value("baseColorFactor", nlohmann::json::array({ 1, 1, 1, 1 }));
                ASSERT_EQ(baseColorFactor.size(), 4);
                Image image;
                if (pbr.contains("baseColorTexture")) {
                    ASSERT_TRUE(
                      readScatterTexture(gltf, tmp.path, pbr.at("baseColorTexture"), image));
                    ASSERT_EQ(image.width, 4);
                    ASSERT_EQ(image.height, 1);
                    ASSERT_GE(image.channels, 3);
                }
                for (size_t p = 0; p < (weightTexture ? weights.size() : 1); ++p) {
                    const GfVec3f expected = expectedExportColor(p);
                    for (int c = 0; c < 3; ++c) {
                        const float texel = image.isEmpty()
                                              ? 1.0f
                                              : srgbToLinear(image.pixels[p * image.channels + c]);
                        const float color = texel * baseColorFactor.at(c).get<float>();
                        EXPECT_NEAR(linearToSRGB(color) * 255.0f,
                                    linearToSRGB(expected[c]) * 255.0f,
                                    0.5001f);
                    }
                }
                EXPECT_EQ(exported.at("extensions").contains("KHR_materials_coat"), texturedTint);
                EXPECT_EQ(exported.at("extensions").contains("KHR_materials_clearcoat"),
                          texturedTint);
                stage = openAssetStage(output.string());
                ASSERT_TRUE(stage);
            }
        }
    }
}

// Helper: return the baseColorFactor array of the material with the given name, or a null JSON
// value if no such material (or factor) exists.
static nlohmann::json
getBaseColorFactor(const nlohmann::json& gltf, const std::string& materialName)
{
    if (!gltf.contains("materials"))
        return nullptr;
    for (const auto& material : gltf["materials"]) {
        if (material.value("name", std::string()) == materialName) {
            try {
                return material.at("pbrMetallicRoughness").at("baseColorFactor");
            } catch (const nlohmann::json::out_of_range&) {
                return nullptr;
            }
        }
    }
    return nullptr;
}

// OpenPBR base_weight export — the diffuse albedo is base_color * base_weight, but glTF has no
// separate base weight, so the exporter must fold the weight into baseColorFactor.  A material
// with base_weight = 1.0 must export unchanged.  Only the native OpenPBR export path reads
// base_weight, so this test is meaningless when native processing is disabled.
TEST(GlTFSanityTests, ExportOpenPbrBaseWeight)
{
    if (!adobe::usd::isNativeOpenPbrProcessingEnabled()) {
        GTEST_SKIP() << "base_weight is only read on the native OpenPBR export path";
    }

    UsdStageRefPtr stage = openAssetStage(assetDir + "openpbr_base_weight.usda");
    ASSERT_TRUE(stage) << "Failed to open openpbr_base_weight.usda";

    std::string outPath = assetDir + "ExportOpenPbrBaseWeight_out.gltf";
    stage->Export(outPath);

    nlohmann::json gltf = parseExportedGltf(outPath);
    ASSERT_FALSE(gltf.is_null()) << "Could not parse exported GLTF: " << outPath;

    // base_color (0.041, 0.5, 0.5) * base_weight 0.8 = (0.0328, 0.4, 0.4).
    nlohmann::json weighted = getBaseColorFactor(gltf, "WeightedMaterial");
    ASSERT_FALSE(weighted.is_null()) << "WeightedMaterial baseColorFactor not found";
    ASSERT_EQ(weighted.size(), 4u) << "baseColorFactor should have 4 components";
    EXPECT_NEAR(weighted[0].get<double>(), 0.0328, 1e-4)
      << "base_weight 0.8 was not folded into baseColorFactor";
    EXPECT_NEAR(weighted[1].get<double>(), 0.4, 1e-4);
    EXPECT_NEAR(weighted[2].get<double>(), 0.4, 1e-4);

    // base_weight 1.0 must leave base_color untouched.
    nlohmann::json unit = getBaseColorFactor(gltf, "UnitWeightMaterial");
    ASSERT_FALSE(unit.is_null()) << "UnitWeightMaterial baseColorFactor not found";
    ASSERT_EQ(unit.size(), 4u) << "baseColorFactor should have 4 components";
    EXPECT_NEAR(unit[0].get<double>(), 0.041, 1e-4)
      << "base_weight 1.0 should not change baseColorFactor";
    EXPECT_NEAR(unit[1].get<double>(), 0.5, 1e-4);
    EXPECT_NEAR(unit[2].get<double>(), 0.5, 1e-4);
}

// --- External-resource URI safety --------------------------------------------------------
// The glTF importer must not resolve attacker-controlled external-resource URIs
// (buffers[].uri / images[].uri) that reach outside the asset's base directory: path
// traversal, absolute paths, UNC paths and remote schemes. For images the read doubles as an
// exfiltration channel (the file's bytes are embedded as a texture), so these tests use a
// real on-disk "canary" file and assert its bytes never end up in the imported USD.

namespace {

// Distinctive so a leaked canary read would be unmistakable in served texture bytes.
const std::string kCanaryContents = "CANARY_SECRET_DO_NOT_LEAK_0123456789ABCDEF";

// Total number of bytes backing every UsdUVTexture "file" input on the stage. A rejected
// external image is imported with no bytes, so this is 0 when the resource was skipped.
size_t
totalServedTextureBytes(const UsdStageRefPtr& stage)
{
    size_t total = 0;
    ArResolver& resolver = ArGetResolver();
    for (const UsdPrim& prim : stage->Traverse()) {
        UsdShadeShader shader(prim);
        if (!shader) {
            continue;
        }
        TfToken id;
        if (!shader.GetShaderId(&id) || id != TfToken("UsdUVTexture")) {
            continue;
        }
        UsdShadeInput fileInput = shader.GetInput(TfToken("file"));
        SdfAssetPath assetPath;
        if (!fileInput || !fileInput.Get(&assetPath)) {
            continue;
        }
        const std::string resolved = assetPath.GetResolvedPath();
        if (resolved.empty()) {
            continue;
        }
        std::shared_ptr<ArAsset> asset = resolver.OpenAsset(ArResolvedPath(resolved));
        if (asset) {
            total += asset->GetSize();
        }
    }
    return total;
}

} // namespace

TEST(GlTFSecurityTests, ScatterRejectsOversizedCombinedTextureDimensions)
{
    using namespace adobe::usd;
    if (!isNativeOpenPbrProcessingEnabled()) {
        GTEST_SKIP() << "Scatter conversion requires native OpenPBR processing";
    }
    constexpr int dimension = 32768;
    ASSERT_GT(static_cast<size_t>(dimension) * dimension * 3,
              static_cast<size_t>(std::numeric_limits<int>::max()));
    ScopedTempDir tmp("usdff_oversized_scatter_");
    ASSERT_FALSE(tmp.path.empty());
    Image multiscatter, strength;
    ASSERT_TRUE(multiscatter.allocate(dimension, 1, 3));
    ASSERT_TRUE(strength.allocate(1, dimension, 4));
    multiscatter.set(0.5f, 0.5f, 0.5f, 1.0f);
    strength.set(0.1f, 0.2f, 0.3f, 0.5f);
    ImageAsset colorAsset, strengthAsset;
    colorAsset.format = strengthAsset.format = ImageFormatPng;
    ASSERT_TRUE(multiscatter.write(colorAsset));
    ASSERT_TRUE(strength.write(strengthAsset));
    ASSERT_TRUE(writeBytes(tmp.path / "multiscatter.png",
                           std::string(colorAsset.image.begin(), colorAsset.image.end())));
    ASSERT_TRUE(writeBytes(tmp.path / "strength.png",
                           std::string(strengthAsset.image.begin(), strengthAsset.image.end())));
    auto source = parseExportedGltf(assetDir + "TransmissionVolumetric.gltf");
    ASSERT_FALSE(source.is_null());
    std::filesystem::copy_file(std::filesystem::path(assetDir) / "Cube.bin", tmp.path / "Cube.bin");
    source["images"] = { { { "uri", "multiscatter.png" } }, { { "uri", "strength.png" } } };
    source["textures"] = { { { "source", 0 } }, { { "source", 1 } } };
    source["extensionsUsed"] = { "KHR_materials_transmission",
                                 "KHR_materials_volume",
                                 "KHR_materials_scatter" };
    auto& extensions = source["materials"][0]["extensions"];
    extensions["KHR_materials_transmission"] = { { "transmissionFactor", 1.0 } };
    extensions["KHR_materials_volume"] = { { "thicknessFactor", 1.0 },
                                           { "attenuationDistance", 1.0 },
                                           { "attenuationColor", { 0.5, 0.7, 0.9 } } };
    extensions["KHR_materials_scatter"] = { { "multiscatterColorTexture", { { "index", 0 } } },
                                            { "scatterStrengthTexture", { { "index", 1 } } },
                                            { "scatterStrengthFactor", 1.0 } };
    const auto path = tmp.path / "OversizedScatter.gltf";
    ASSERT_TRUE(writeBytes(path, source.dump()));
    EXPECT_FALSE(openAssetStage(path.string()))
      << "A rejected scatter conversion must fail import, not publish a partial material";
    for (const char* image : { "multiscatter.png", "strength.png" }) {
        EXPECT_FALSE(ArGetResolver().OpenAsset(
          ArResolvedPath(ArJoinPackageRelativePath(path.string(), image))))
          << "A failed material conversion must not publish a partial image cache";
    }
}

// A traversal image URI must not be read or embedded. Import still succeeds (image loading is
// non-critical) but the canary file's bytes must not appear in any texture.
TEST(GlTFSecurityTests, ImageTraversalUriNotEmbedded)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeFile(tmp.path / "secret.png", kCanaryContents);
    std::error_code ec;
    std::filesystem::create_directory(tmp.path / "asset", ec);

    const std::string gltf = R"({
        "asset": { "version": "2.0" },
        "images":    [ { "uri": "../secret.png" } ],
        "textures":  [ { "source": 0 } ],
        "materials": [ { "pbrMetallicRoughness": { "baseColorTexture": { "index": 0 } } } ]
    })";
    const std::filesystem::path gltfPath = tmp.path / "asset" / "evil.gltf";
    writeFile(gltfPath, gltf);

    UsdStageRefPtr stage = openAssetStage(gltfPath.string());
    ASSERT_TRUE(stage) << "import must not crash; the unsafe image is simply skipped";
    EXPECT_EQ(totalServedTextureBytes(stage), 0u)
      << "traversal image URI was read and embedded as a texture";
}

// Same as above but with the traversal percent-encoded, proving we decode before validating.
TEST(GlTFSecurityTests, ImagePercentEncodedTraversalNotEmbedded)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeFile(tmp.path / "secret.png", kCanaryContents);
    std::error_code ec;
    std::filesystem::create_directory(tmp.path / "asset", ec);

    const std::string gltf = R"({
        "asset": { "version": "2.0" },
        "images":    [ { "uri": "%2e%2e/secret.png" } ],
        "textures":  [ { "source": 0 } ],
        "materials": [ { "pbrMetallicRoughness": { "baseColorTexture": { "index": 0 } } } ]
    })";
    const std::filesystem::path gltfPath = tmp.path / "asset" / "evil.gltf";
    writeFile(gltfPath, gltf);

    UsdStageRefPtr stage = openAssetStage(gltfPath.string());
    ASSERT_TRUE(stage);
    EXPECT_EQ(totalServedTextureBytes(stage), 0u)
      << "percent-encoded traversal image URI slipped past validation";
}

// A percent-encoded NUL ("..%00") decodes to "..\0". Without the control-character check the
// embedded NUL makes the component look like an ordinary filename to the per-component traversal
// test, yet the OS can truncate the path at the NUL back to ".." — a traversal. Rejecting any
// control character in the decoded URI closes this class.
TEST(GlTFSecurityTests, ImageEmbeddedNulTraversalNotEmbedded)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeFile(tmp.path / "secret.png", kCanaryContents);
    std::error_code ec;
    std::filesystem::create_directory(tmp.path / "asset", ec);

    const std::string gltf = R"({
        "asset": { "version": "2.0" },
        "images":    [ { "uri": "..%00/secret.png" } ],
        "textures":  [ { "source": 0 } ],
        "materials": [ { "pbrMetallicRoughness": { "baseColorTexture": { "index": 0 } } } ]
    })";
    const std::filesystem::path gltfPath = tmp.path / "asset" / "evil.gltf";
    writeFile(gltfPath, gltf);

    UsdStageRefPtr stage = openAssetStage(gltfPath.string());
    ASSERT_TRUE(stage);
    EXPECT_EQ(totalServedTextureBytes(stage), 0u)
      << "URI with an embedded NUL (\"..%00/\") slipped past validation";
}

// A UNC image URI (reaching an attacker-controlled SMB server) must be rejected.
TEST(GlTFSecurityTests, ImageUncUriNotEmbedded)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());

    const std::string gltf = R"({
        "asset": { "version": "2.0" },
        "images":    [ { "uri": "\\\\evilhost\\share\\secret.png" } ],
        "textures":  [ { "source": 0 } ],
        "materials": [ { "pbrMetallicRoughness": { "baseColorTexture": { "index": 0 } } } ]
    })";
    const std::filesystem::path gltfPath = tmp.path / "unc.gltf";
    writeFile(gltfPath, gltf);

    UsdStageRefPtr stage = openAssetStage(gltfPath.string());
    ASSERT_TRUE(stage);
    EXPECT_EQ(totalServedTextureBytes(stage), 0u) << "UNC image URI was resolved";
}

// A traversal buffer URI reads (and size-oracles) an arbitrary file; rejecting it fails the
// required-buffer load, so the import fails outright rather than reading the canary.
TEST(GlTFSecurityTests, BufferTraversalUriRejected)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeFile(tmp.path / "secret.bin", kCanaryContents);
    std::error_code ec;
    std::filesystem::create_directory(tmp.path / "asset", ec);

    const std::string gltf = R"({
        "asset": { "version": "2.0" },
        "buffers": [ { "uri": "../secret.bin", "byteLength": )" +
                             std::to_string(kCanaryContents.size()) + R"( } ]
    })";
    const std::filesystem::path gltfPath = tmp.path / "asset" / "evilbuf.gltf";
    writeFile(gltfPath, gltf);

    UsdStageRefPtr stage = openAssetStage(gltfPath.string());
    EXPECT_FALSE(stage) << "traversal buffer URI must be rejected (import should fail)";
}

// An absolute buffer path must be rejected regardless of the base directory.
TEST(GlTFSecurityTests, BufferAbsoluteUriRejected)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    const std::filesystem::path secret = tmp.path / "secret.bin";
    writeFile(secret, kCanaryContents);

    // Absolute path to the real canary, JSON-escaped for backslashes on Windows-style paths.
    std::string absPath = secret.string();
    std::string escaped;
    for (char c : absPath) {
        if (c == '\\') {
            escaped += "\\\\";
        } else {
            escaped += c;
        }
    }

    const std::string gltf = R"({
        "asset": { "version": "2.0" },
        "buffers": [ { "uri": ")" +
                             escaped + R"(", "byteLength": )" +
                             std::to_string(kCanaryContents.size()) + R"( } ]
    })";
    const std::filesystem::path gltfPath = tmp.path / "abs.gltf";
    writeFile(gltfPath, gltf);

    UsdStageRefPtr stage = openAssetStage(gltfPath.string());
    EXPECT_FALSE(stage) << "absolute buffer URI must be rejected (import should fail)";
}

// Percent-encoded traversal in a buffer URI must also be rejected.
TEST(GlTFSecurityTests, BufferPercentEncodedTraversalRejected)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeFile(tmp.path / "secret.bin", kCanaryContents);
    std::error_code ec;
    std::filesystem::create_directory(tmp.path / "asset", ec);

    const std::string gltf = R"({
        "asset": { "version": "2.0" },
        "buffers": [ { "uri": "%2e%2e/secret.bin", "byteLength": )" +
                             std::to_string(kCanaryContents.size()) + R"( } ]
    })";
    const std::filesystem::path gltfPath = tmp.path / "asset" / "evilbuf.gltf";
    writeFile(gltfPath, gltf);

    UsdStageRefPtr stage = openAssetStage(gltfPath.string());
    EXPECT_FALSE(stage) << "percent-encoded traversal buffer URI slipped past validation";
}

// Regression: a legitimate relative texture next to the glTF must still load.
TEST(GlTFSecurityTests, RelativeTextureStillLoads)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    const std::string texBytes(128, 'T');
    writeFile(tmp.path / "localtex.png", texBytes);

    const std::string gltf = R"({
        "asset": { "version": "2.0" },
        "images":    [ { "uri": "localtex.png" } ],
        "textures":  [ { "source": 0 } ],
        "materials": [ { "pbrMetallicRoughness": { "baseColorTexture": { "index": 0 } } } ]
    })";
    const std::filesystem::path gltfPath = tmp.path / "good.gltf";
    writeFile(gltfPath, gltf);

    UsdStageRefPtr stage = openAssetStage(gltfPath.string());
    ASSERT_TRUE(stage);
    EXPECT_EQ(totalServedTextureBytes(stage), texBytes.size())
      << "legitimate relative texture was not loaded";
}

// External files are read through the asset resolver; a percent-encoded name inside a directory
// whose name contains a space must resolve to the file on disk.
TEST(GlTFSecurityTests, EncodedTextureNameInDirectoryWithSpaceLoads)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    const std::filesystem::path dir = tmp.path / "asset dir";
    std::error_code ec;
    std::filesystem::create_directory(dir, ec);
    const std::string texBytes(64, 'T');
    writeFile(dir / "my tex.png", texBytes);

    const std::string gltf = R"({
        "asset": { "version": "2.0" },
        "images":    [ { "uri": "my%20tex.png" } ],
        "textures":  [ { "source": 0 } ],
        "materials": [ { "pbrMetallicRoughness": { "baseColorTexture": { "index": 0 } } } ]
    })";
    const std::filesystem::path gltfPath = dir / "good.gltf";
    writeFile(gltfPath, gltf);

    UsdStageRefPtr stage = openAssetStage(gltfPath.string());
    ASSERT_TRUE(stage);
    EXPECT_EQ(totalServedTextureBytes(stage), texBytes.size())
      << "texture with an encoded name was not loaded";
}

// The case of a texture's file extension does not matter.
TEST(GlTFSanityTests, UpperCaseTextureExtensionLoads)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    const std::string texBytes(128, 'T');
    writeFile(tmp.path / "Wood.PNG", texBytes);
    writeFile(tmp.path / "Bark.JPG", texBytes);

    const std::string gltf = R"({
        "asset": { "version": "2.0" },
        "images":    [ { "uri": "Wood.PNG" }, { "uri": "Bark.JPG" } ],
        "textures":  [ { "source": 0 }, { "source": 1 } ],
        "materials": [ { "pbrMetallicRoughness": { "baseColorTexture": { "index": 0 } } },
                       { "pbrMetallicRoughness": { "baseColorTexture": { "index": 1 } } } ]
    })";
    const std::filesystem::path gltfPath = tmp.path / "good.gltf";
    writeFile(gltfPath, gltf);

    UsdStageRefPtr stage = openAssetStage(gltfPath.string());
    ASSERT_TRUE(stage);
    EXPECT_EQ(totalServedTextureBytes(stage), 2 * texBytes.size());
}

// Regression: a data:-embedded image must still load (no external file involved).
TEST(GlTFSecurityTests, DataUriImageStillLoads)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());

    // "ABCD" (4 bytes) base64-encoded; the custom image loader stores the bytes as-is.
    const std::string gltf = R"({
        "asset": { "version": "2.0" },
        "images":    [ { "uri": "data:image/png;base64,QUJDRA==" } ],
        "textures":  [ { "source": 0 } ],
        "materials": [ { "pbrMetallicRoughness": { "baseColorTexture": { "index": 0 } } } ]
    })";
    const std::filesystem::path gltfPath = tmp.path / "dataimg.gltf";
    writeFile(gltfPath, gltf);

    UsdStageRefPtr stage = openAssetStage(gltfPath.string());
    ASSERT_TRUE(stage);
    EXPECT_GT(totalServedTextureBytes(stage), 0u) << "data: embedded image failed to load";
}

// Regression: a data:-embedded buffer must still load.
TEST(GlTFSecurityTests, DataUriBufferStillLoads)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());

    const std::string gltf = R"({
        "asset": { "version": "2.0" },
        "buffers": [ { "uri": "data:application/octet-stream;base64,QUJDRA==", "byteLength": 4 } ]
    })";
    const std::filesystem::path gltfPath = tmp.path / "databuf.gltf";
    writeFile(gltfPath, gltf);

    UsdStageRefPtr stage = openAssetStage(gltfPath.string());
    EXPECT_TRUE(stage) << "data: embedded buffer failed to load";
}

// Windows strips trailing spaces and dots from each path component when resolving, so a
// component like ".. " (dot-dot-space) is not literally ".." yet still resolves to the parent
// directory. It must be rejected. Fails without the fix (exact "==" compare against ".." lets
// ".. " through). The canary is placed at both resolution targets so the test fails without the
// fix on either platform: the literal ".. " subdirectory (POSIX, where ".. " is a distinct
// name) and the real parent (Windows, where the trailing space is stripped).
TEST(GlTFSecurityTests, ImageTrailingSpaceTraversalNotEmbedded)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    std::error_code ec;
    std::filesystem::create_directory(tmp.path / "asset", ec);

    // Windows-normalized resolution target: asset/.. /secret.png -> tmp/secret.png.
    writeFile(tmp.path / "secret.png", kCanaryContents);
    // POSIX literal-component target: asset/".. "/secret.png (".. " is a valid, distinct name).
    const std::filesystem::path literalDir = tmp.path / "asset" / ".. ";
    std::error_code ec2;
    std::filesystem::create_directory(literalDir, ec2);
    {
        std::ofstream f(literalDir / "secret.png", std::ios::out | std::ios::binary);
        if (f.is_open()) {
            f.write(kCanaryContents.data(), static_cast<std::streamsize>(kCanaryContents.size()));
        }
    }

    // Literal ".. " component in the URI (no percent-encoding needed to reach the trimming bug).
    const std::string gltf = R"({
        "asset": { "version": "2.0" },
        "images":    [ { "uri": ".. /secret.png" } ],
        "textures":  [ { "source": 0 } ],
        "materials": [ { "pbrMetallicRoughness": { "baseColorTexture": { "index": 0 } } } ]
    })";
    const std::filesystem::path gltfPath = tmp.path / "asset" / "evil.gltf";
    writeFile(gltfPath, gltf);

    UsdStageRefPtr stage = openAssetStage(gltfPath.string());
    ASSERT_TRUE(stage) << "import must not crash; the unsafe image is simply skipped";
    EXPECT_EQ(totalServedTextureBytes(stage), 0u)
      << "trailing-space traversal image URI (\".. /\") was read and embedded as a texture";
}

// Regression guard for the hasRemoteScheme branch (previously had zero test coverage): a
// remote-scheme image URI must be rejected rather than resolved, so an import can never be
// turned into an SSRF / exfiltration request.
TEST(GlTFSecurityTests, ImageRemoteSchemeUriNotEmbedded)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeFile(tmp.path / "secret.png", kCanaryContents);

    const std::string gltf = R"({
        "asset": { "version": "2.0" },
        "images":    [ { "uri": "http://127.0.0.1/secret.png" } ],
        "textures":  [ { "source": 0 } ],
        "materials": [ { "pbrMetallicRoughness": { "baseColorTexture": { "index": 0 } } } ]
    })";
    const std::filesystem::path gltfPath = tmp.path / "remote.gltf";
    writeFile(gltfPath, gltf);

    UsdStageRefPtr stage = openAssetStage(gltfPath.string());
    ASSERT_TRUE(stage) << "import must not crash; the remote image is simply skipped";
    EXPECT_EQ(totalServedTextureBytes(stage), 0u) << "remote-scheme image URI was resolved";
}

// A Windows drive-RELATIVE URI ("C:secret.png" — drive letter + colon, no separator) resolves
// against that drive's current directory and escapes the asset's base directory, but is not an
// absolute path in the "C:\" sense the earlier check looked for. It must be rejected. Fails
// without the fix (isAbsolutePathFromAnyOS required a separator after the colon). On POSIX
// "C:secret.png" is a legal ordinary filename, so the canary is written there to make the test
// fail without the fix; on Windows the name is invalid and simply won't be created (the check is
// still exercised — it just can't serve the canary there).
TEST(GlTFSecurityTests, ImageDriveRelativeUriNotEmbedded)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    std::error_code ec;
    std::filesystem::create_directory(tmp.path / "asset", ec);

    // Best-effort: on POSIX this creates a file literally named "C:secret.png" next to the glTF,
    // which is exactly where "C:secret.png" resolves relative to the base dir.
    {
        std::ofstream f(tmp.path / "asset" / "C:secret.png", std::ios::out | std::ios::binary);
        if (f.is_open()) {
            f.write(kCanaryContents.data(), static_cast<std::streamsize>(kCanaryContents.size()));
        }
    }

    const std::string gltf = R"({
        "asset": { "version": "2.0" },
        "images":    [ { "uri": "C:secret.png" } ],
        "textures":  [ { "source": 0 } ],
        "materials": [ { "pbrMetallicRoughness": { "baseColorTexture": { "index": 0 } } } ]
    })";
    const std::filesystem::path gltfPath = tmp.path / "asset" / "evil.gltf";
    writeFile(gltfPath, gltf);

    UsdStageRefPtr stage = openAssetStage(gltfPath.string());
    ASSERT_TRUE(stage) << "import must not crash; the unsafe image is simply skipped";
    EXPECT_EQ(totalServedTextureBytes(stage), 0u)
      << "drive-relative image URI (\"C:secret.png\") was read and embedded as a texture";
}

// Component-level canary for the defense-in-depth hardening of isParentTraversalComponent: a
// component of dots plus control-byte "filler" (e.g. a decoded "..\0" from "..%00") must be judged
// traversal, and a control byte must never downgrade a ".." reference to a "safe" ordinary
// filename. A real name like "..foo" carries an ordinary character and stays non-traversal. This
// exercises the guard directly, since the URI-level control-character reject (hasControlCharacters)
// short-circuits before hasParentTraversal is reached on the import path.
TEST(GlTFSecurityTests, ParentTraversalComponentTreatsControlBytesAsFiller)
{
    using adobe::usd::isParentTraversalComponent;

    // Traversal: literal "..", Windows dot/space trimming, and dots + control-byte filler.
    EXPECT_TRUE(isParentTraversalComponent(".."));
    EXPECT_TRUE(isParentTraversalComponent(".. "));
    EXPECT_TRUE(isParentTraversalComponent(std::string("..\0", 3)))
      << "\"..\\0\" (decoded \"..%00\") must be treated as traversal, not an ordinary filename";
    EXPECT_TRUE(isParentTraversalComponent(std::string("..\x01\x1f", 4)));

    // Not traversal: real filenames and the harmless current-directory reference.
    EXPECT_FALSE(isParentTraversalComponent("..foo"))
      << "\"..foo\" is a legitimate filename, not a parent reference";
    EXPECT_FALSE(isParentTraversalComponent(std::string("..\0foo", 6)))
      << "an ordinary character after the control byte means a real name, not \"..\"";
    EXPECT_FALSE(isParentTraversalComponent("."));
    EXPECT_FALSE(isParentTraversalComponent("texture.png"));
}

// A skin whose inverseBindMatrices accessor declares count == joints (so the count-match guard
// passes) but points at a buffer view too small to hold them. getAccessorElementCount returns 0
// for the non-fitting accessor, so the matrix array is empty; the import must skip the accessor
// rather than index the empty array over joints.size() elements (an out-of-bounds read that
// SIGSEGVs before the fix).
TEST(GlTFSecurityTests, SkinInverseBindMatricesUndersizedBufferViewRejected)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());

    // The buffer view holds 64 bytes (one MAT4), but the accessor declares two MAT4s (128 bytes).
    // The buffer is 64 zero bytes, base64-encoded inline.
    const std::string gltf = R"({
        "asset": { "version": "2.0" },
        "scenes": [ { "nodes": [0] } ],
        "scene": 0,
        "nodes": [
            { "name": "root", "children": [1, 2] },
            { "name": "jointA" },
            { "name": "jointB" }
        ],
        "skins": [ { "joints": [1, 2], "inverseBindMatrices": 0 } ],
        "accessors": [ { "bufferView": 0, "componentType": 5126, "count": 2, "type": "MAT4" } ],
        "bufferViews": [ { "buffer": 0, "byteOffset": 0, "byteLength": 64 } ],
        "buffers": [ { "byteLength": 64,
                       "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA==" } ]
    })";
    const std::filesystem::path gltfPath = tmp.path / "undersized_ibm.gltf";
    writeFile(gltfPath, gltf);

    UsdStageRefPtr stage = openAssetStage(gltfPath.string());
    ASSERT_TRUE(stage) << "import must not crash; the non-fitting inverse-bind-matrices accessor "
                          "must be skipped";
}

// A mesh whose POSITION and index accessors both declare a large count that does not fit their
// buffer views. getAccessorElementCount returns 0 for such an accessor, so the vertex count is
// bounded to 0 and getIndices' invalid-index fallback sizes from that bounded count rather than
// the raw, attacker-controlled accessor.count (which would drive a multi-gigabyte allocation). A
// modest non-fitting count keeps the assertion deterministic: the mesh must import empty, proving
// the count is bounded at its source rather than honored.
TEST(GlTFSecurityTests, MeshWithNonFittingAccessorsImportsEmpty)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());

    // buffer view 0 holds 12 bytes (one VEC3); buffer view 1 holds 2 bytes (one USHORT). Both
    // accessors declare count 100, so neither fits. The buffer is 14 zero bytes, base64-encoded.
    const std::string gltf = R"({
        "asset": { "version": "2.0" },
        "scenes": [ { "nodes": [0] } ],
        "scene": 0,
        "nodes": [ { "name": "meshNode", "mesh": 0 } ],
        "meshes": [ { "primitives": [ { "attributes": { "POSITION": 0 }, "indices": 1, "mode": 4 } ] } ],
        "accessors": [
            { "bufferView": 0, "componentType": 5126, "count": 100, "type": "VEC3" },
            { "bufferView": 1, "componentType": 5123, "count": 100, "type": "SCALAR" }
        ],
        "bufferViews": [
            { "buffer": 0, "byteOffset": 0,  "byteLength": 12 },
            { "buffer": 0, "byteOffset": 12, "byteLength": 2 }
        ],
        "buffers": [ { "byteLength": 14,
                       "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAAA=" } ]
    })";
    const std::filesystem::path gltfPath = tmp.path / "undersized_mesh.gltf";
    writeFile(gltfPath, gltf);

    UsdStageRefPtr stage = openAssetStage(gltfPath.string());
    ASSERT_TRUE(stage) << "import must not crash or over-allocate on non-fitting mesh accessors";

    UsdGeomMesh mesh;
    for (const UsdPrim& prim : stage->Traverse()) {
        if (prim.IsA<UsdGeomMesh>()) {
            mesh = UsdGeomMesh(prim);
            break;
        }
    }
    ASSERT_TRUE(mesh) << "expected an (empty) mesh prim for the primitive";

    VtVec3fArray points;
    mesh.GetPointsAttr().Get(&points);
    EXPECT_TRUE(points.empty())
      << "non-fitting POSITION accessor was honored instead of bounded to 0";
}

// A primitive whose index accessor does not fit its buffer view or is not of an unsigned integer
// type, or whose positions have sparse data outside the buffer views, is skipped.
TEST(GlTFSecurityTests, PrimitivesWithUnreadableAccessorsAreSkipped)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    const float positions[] = { 0, 0, 0, 1, 0, 0, 0, 1, 0 };
    const uint16_t indices[] = { 0, 1, 2, 0 };
    std::string data(reinterpret_cast<const char*>(positions), sizeof(positions));
    data.append(reinterpret_cast<const char*>(indices), sizeof(indices));
    writeFile(tmp.path / "unreadable.bin", data);
    writeFile(tmp.path / "unreadable.gltf", R"({
        "asset": { "version": "2.0" },
        "buffers": [ { "uri": "unreadable.bin", "byteLength": 44 } ],
        "bufferViews": [ { "buffer": 0, "byteLength": 36 },
                         { "buffer": 0, "byteOffset": 36, "byteLength": 8 } ],
        "accessors": [
            { "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
              "min": [ 0, 0, 0 ], "max": [ 1, 1, 0 ] },
            { "bufferView": 1, "componentType": 5123, "count": 3, "type": "SCALAR" },
            { "bufferView": 1, "componentType": 5123, "count": 100, "type": "SCALAR" },
            { "bufferView": 0, "componentType": 5126, "count": 3, "type": "SCALAR" },
            { "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
              "min": [ 0, 0, 0 ], "max": [ 1, 1, 0 ],
              "sparse": { "count": 1, "indices": { "bufferView": 5, "componentType": 5123 },
                          "values": { "bufferView": 6 } } }
        ],
        "meshes": [ { "primitives": [
            { "attributes": { "POSITION": 0 }, "indices": 1 },
            { "attributes": { "POSITION": 0 }, "indices": 2 },
            { "attributes": { "POSITION": 0 }, "indices": 3 },
            { "attributes": { "POSITION": 4 }, "indices": 1 } ] } ],
        "nodes": [ { "mesh": 0 } ],
        "scenes": [ { "nodes": [ 0 ] } ],
        "scene": 0
    })");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "unreadable.gltf").string());
    ASSERT_TRUE(stage);

    int meshes = 0;
    int meshesWithPoints = 0;
    for (const UsdPrim& prim : stage->Traverse()) {
        if (prim.IsA<UsdGeomMesh>()) {
            ++meshes;
            VtVec3fArray points;
            UsdGeomMesh(prim).GetPointsAttr().Get(&points);
            meshesWithPoints += points.empty() ? 0 : 1;
        }
    }
    EXPECT_EQ(meshes, 4);
    EXPECT_EQ(meshesWithPoints, 1);
}

// Interleaved vertices may end with their last attribute, without padding up to the stride. One
// vertex more than that does not fit.
TEST(GlTFSanityTests, InterleavedVerticesWithoutTrailingPadding)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    // Stride 16: a VEC3 position and 4 unused bytes, which the last vertex leaves out
    const float vertices[] = { 0, 0, 0, 9, 1, 0, 0, 9, 0, 1, 0 };
    writeFile(tmp.path / "interleaved.bin",
              std::string(reinterpret_cast<const char*>(vertices), sizeof(vertices)));
    writeFile(tmp.path / "interleaved.gltf", R"({
        "asset": { "version": "2.0" },
        "buffers": [ { "uri": "interleaved.bin", "byteLength": 44 } ],
        "bufferViews": [ { "buffer": 0, "byteLength": 44, "byteStride": 16 } ],
        "accessors": [
            { "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
              "min": [ 0, 0, 0 ], "max": [ 1, 1, 0 ] },
            { "bufferView": 0, "componentType": 5126, "count": 4, "type": "VEC3",
              "min": [ 0, 0, 0 ], "max": [ 1, 1, 0 ] }
        ],
        "meshes": [ { "primitives": [ { "attributes": { "POSITION": 0 } },
                                      { "attributes": { "POSITION": 1 } } ] } ],
        "nodes": [ { "mesh": 0 } ],
        "scenes": [ { "nodes": [ 0 ] } ],
        "scene": 0
    })");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "interleaved.gltf").string());
    ASSERT_TRUE(stage);

    std::vector<VtVec3fArray> meshPoints;
    for (const UsdPrim& prim : stage->Traverse()) {
        if (prim.IsA<UsdGeomMesh>()) {
            UsdGeomMesh(prim).GetPointsAttr().Get(&meshPoints.emplace_back());
        }
    }
    ASSERT_EQ(meshPoints.size(), 2u);
    EXPECT_EQ(meshPoints[0],
              VtVec3fArray({ GfVec3f(0, 0, 0), GfVec3f(1, 0, 0), GfVec3f(0, 1, 0) }));
    EXPECT_TRUE(meshPoints[1].empty());
}

// The global transform of a node of the glTF nodes in `nodes`, by the rules of glTF. The animation
// turns `animatedNode` from `turns[0]` at time 0 to `turns[1]` at time 1.
static GfMatrix4d
getGltfGlobalTransform(const nlohmann::json& nodes,
                       int nodeIndex,
                       int animatedNode,
                       const GfQuatd (&turns)[2],
                       double time)
{
    const nlohmann::json& node = nodes[nodeIndex];
    GfMatrix4d m(1);
    if (node.contains("matrix")) {
        const std::vector<double> values = node["matrix"];
        for (int i = 0; i < 16; i++) {
            m[i / 4][i % 4] = values[i];
        }
    } else {
        const std::vector<double> t = node.value("translation", std::vector<double>{ 0, 0, 0 });
        const std::vector<double> r = node.value("rotation", std::vector<double>{ 0, 0, 0, 1 });
        const std::vector<double> s = node.value("scale", std::vector<double>{ 1, 1, 1 });
        const GfQuatd rotation = nodeIndex == animatedNode ? GfSlerp(time, turns[0], turns[1])
                                                           : GfQuatd(r[3], r[0], r[1], r[2]);
        m = GfMatrix4d().SetScale(GfVec3d(s[0], s[1], s[2])) *
            GfMatrix4d(GfRotation(rotation), GfVec3d(t[0], t[1], t[2]));
    }
    for (size_t parent = 0; parent < nodes.size(); parent++) {
        for (int child : nodes[parent].value("children", std::vector<int>())) {
            if (child == nodeIndex) {
                m *= getGltfGlobalTransform(
                  nodes, static_cast<int>(parent), animatedNode, turns, time);
            }
        }
    }
    return m;
}

// Imports a glTF file with the given nodes and skins, and expects the skinned points that the rules
// of glTF give. Mesh 0 is a triangle whose vertices follow the first joint of a skin, the second
// joint, and both. Accessor 3 has the inverse bind matrices for two joints, accessor 6 one more.
// The animation turns `animatedNode`, unless that is -1.
static void
testSkinnedPoints(const std::string& nodesJson, const std::string& skinsJson, int animatedNode)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    const nlohmann::json nodes = nlohmann::json::parse(nodesJson);
    const nlohmann::json skins = nlohmann::json::parse(skinsJson);

    const GfVec3d positions[] = { { 1, 0, 0 }, { 0, 2, 0 }, { 1, 1, 3 } };
    const double weights[][2] = { { 1, 0 }, { 0, 1 }, { 0.25, 0.75 } };
    const GfMatrix4d inverseBinds[] = {
        GfMatrix4d(GfRotation(GfVec3d(0, 0, 1), 90), GfVec3d(0, -1, 0)),
        GfMatrix4d(GfRotation(GfVec3d(1, 0, 0), 30), GfVec3d(0, -2, 1)),
        GfMatrix4d(1)
    };
    const GfQuatd turns[] = { GfRotation(GfVec3d(1, 0, 0), 20).GetQuat(),
                              GfRotation(GfVec3d(0, 1, 0), 80).GetQuat() };
    std::vector<float> data;
    for (const GfVec3d& position : positions) {
        data.insert(data.end(), position.data(), position.data() + 3);
    }
    for (int i = 0; i < 3; i++) {
        // The indices of the first two joints, in the space of 4 floats
        const uint16_t joints[8] = { 0, 1 };
        data.resize(data.size() + 4);
        memcpy(&data[data.size() - 4], joints, sizeof(joints));
    }
    for (const double (&weight)[2] : weights) {
        data.insert(data.end(), { float(weight[0]), float(weight[1]), 0, 0 });
    }
    for (const GfMatrix4d& matrix : inverseBinds) {
        data.insert(data.end(), matrix.GetArray(), matrix.GetArray() + 16);
    }
    data.insert(data.end(), { 0, 1 });
    for (const GfQuatd& turn : turns) {
        const GfVec3d& v = turn.GetImaginary();
        data.insert(data.end(), { float(v[0]), float(v[1]), float(v[2]), float(turn.GetReal()) });
    }
    writeFile(tmp.path / "skin.bin",
              std::string(reinterpret_cast<const char*>(data.data()), data.size() * sizeof(float)));
    std::string animations;
    if (animatedNode >= 0) {
        animations = R"("animations": [ {
            "samplers": [ { "input": 4, "output": 5 } ],
            "channels": [ { "sampler": 0, "target": { "path": "rotation", "node": )" +
                     std::to_string(animatedNode) + " } } ] } ],";
    }
    writeFile(tmp.path / "skin.gltf", R"({
        "asset": { "version": "2.0" },
        "buffers": [ { "uri": "skin.bin", "byteLength": 364 } ],
        "bufferViews": [ { "buffer": 0, "byteLength": 36 },
                         { "buffer": 0, "byteOffset": 36, "byteLength": 48, "byteStride": 16 },
                         { "buffer": 0, "byteOffset": 84, "byteLength": 48 },
                         { "buffer": 0, "byteOffset": 132, "byteLength": 192 },
                         { "buffer": 0, "byteOffset": 324, "byteLength": 8 },
                         { "buffer": 0, "byteOffset": 332, "byteLength": 32 } ],
        "accessors": [
            { "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
              "min": [ 0, 0, 0 ], "max": [ 1, 2, 3 ] },
            { "bufferView": 1, "componentType": 5123, "count": 3, "type": "VEC4" },
            { "bufferView": 2, "componentType": 5126, "count": 3, "type": "VEC4" },
            { "bufferView": 3, "componentType": 5126, "count": 2, "type": "MAT4" },
            { "bufferView": 4, "componentType": 5126, "count": 2, "type": "SCALAR",
              "min": [ 0 ], "max": [ 1 ] },
            { "bufferView": 5, "componentType": 5126, "count": 2, "type": "VEC4" },
            { "bufferView": 3, "componentType": 5126, "count": 3, "type": "MAT4" }
        ],
        "meshes": [ { "primitives": [
            { "attributes": { "POSITION": 0, "JOINTS_0": 1, "WEIGHTS_0": 2 } } ] } ],
        )" + animations + R"(
        "nodes": )" + nodesJson + R"(,
        "skins": )" + skinsJson + R"(,
        "scenes": [ { "nodes": [ 0 ] } ],
        "scene": 0
    })");
    UsdStageRefPtr stage = openAssetStage((tmp.path / "skin.gltf").string());
    ASSERT_TRUE(stage);

    std::vector<UsdTimeCode> times = { UsdTimeCode::Default() };
    if (animatedNode >= 0) {
        times = { 0.0, 0.5, 1.0 };
    }
    for (UsdTimeCode time : times) {
        // The points of each skinned mesh in USD, in the order of the skins
        std::vector<VtVec3fArray> actual;
        UsdSkelCache cache;
        for (const UsdPrim& prim : stage->Traverse()) {
            UsdSkelRoot skelRoot(prim);
            if (!skelRoot) {
                continue;
            }
            std::vector<UsdSkelBinding> bindings;
            cache.Populate(skelRoot, UsdPrimDefaultPredicate);
            cache.ComputeSkelBindings(skelRoot, &bindings, UsdPrimDefaultPredicate);
            for (const UsdSkelBinding& binding : bindings) {
                UsdSkelSkeletonQuery skelQuery = cache.GetSkelQuery(binding.GetSkeleton());
                VtMatrix4dArray jointTransforms;
                ASSERT_TRUE(skelQuery.ComputeSkinningTransforms(&jointTransforms, time));
                const GfMatrix4d skelToWorld =
                  binding.GetSkeleton().ComputeLocalToWorldTransform(time);
                for (const UsdSkelSkinningQuery& skinningQuery : binding.GetSkinningTargets()) {
                    VtVec3fArray& points = actual.emplace_back();
                    UsdGeomMesh(skinningQuery.GetPrim()).GetPointsAttr().Get(&points);
                    ASSERT_TRUE(skinningQuery.ComputeSkinnedPoints(jointTransforms, &points, time));
                    for (GfVec3f& point : points) {
                        point = GfVec3f(skelToWorld.Transform(point));
                    }
                }
            }
        }

        ASSERT_EQ(actual.size(), skins.size());
        for (size_t s = 0; s < skins.size(); s++) {
            SCOPED_TRACE("skin " + std::to_string(s));
            const std::vector<int> joints = skins[s]["joints"];
            GfVec3f expected[3];
            for (int i = 0; i < 3; i++) {
                GfVec3d point(0);
                for (int j = 0; j < 2; j++) {
                    GfMatrix4d m = getGltfGlobalTransform(nodes,
                                                          joints[j],
                                                          animatedNode,
                                                          turns,
                                                          time.IsDefault() ? 0 : time.GetValue());
                    if (skins[s].contains("inverseBindMatrices")) {
                        m = inverseBinds[j] * m;
                    }
                    point += weights[i][j] * m.Transform(positions[i]);
                }
                expected[i] = GfVec3f(point);
            }
            // The prims need not be in the order of the skins
            const bool isMatch =
              std::any_of(actual.begin(), actual.end(), [&](const VtVec3fArray& points) {
                  return points.size() == 3 && GfIsClose(points[0], expected[0], 1e-4) &&
                         GfIsClose(points[1], expected[1], 1e-4) &&
                         GfIsClose(points[2], expected[2], 1e-4);
              });
            EXPECT_TRUE(isMatch) << "at time " << time << ", expected " << expected[0] << " "
                                 << expected[1] << " " << expected[2] << ", got " << actual[0];
        }
    }
}

// A rotated node that is no joint, between the root of the scene and the first joint. It is the
// skeleton of the skin, or there is none.
TEST(GlTFSanityTests, SkinBelowRotatedNode)
{
    const std::string nodes = R"([
        { "children": [ 1, 4 ], "translation": [ 0, 0, 5 ] },
        { "children": [ 2 ], "rotation": [ 0.6, 0, 0, 0.8 ], "translation": [ 1, 0, 0 ] },
        { "children": [ 3 ], "translation": [ 0, 1, 0 ] },
        { "rotation": [ 0, 0, 0.8, 0.6 ], "translation": [ 0, 2, 0 ] },
        { "mesh": 0, "skin": 0 } ])";
    const std::string joints = R"("joints": [ 2, 3 ], "inverseBindMatrices": 3)";
    for (int animatedNode : { -1, 0, 1, 2, 3 }) {
        SCOPED_TRACE("animated node " + std::to_string(animatedNode));
        testSkinnedPoints(nodes, R"([ { "skeleton": 1, )" + joints + " } ]", animatedNode);
        testSkinnedPoints(nodes, "[ { " + joints + " } ]", animatedNode);
    }
}

// The joints of a skin can have more than one root, with nodes above that are no joints
TEST(GlTFSanityTests, SkinWithSeveralRootJoints)
{
    const std::string nodes = R"([
        { "children": [ 1, 3, 4 ], "scale": [ 2, 2, 2 ] },
        { "children": [ 2 ], "rotation": [ 0.6, 0, 0, 0.8 ], "translation": [ 1, 0, 0 ] },
        { "translation": [ 0, 1, 0 ] },
        { "rotation": [ 0, 0, 0.8, 0.6 ], "translation": [ 0, 2, 0 ] },
        { "mesh": 0, "skin": 0 } ])";
    for (int animatedNode : { -1, 1, 2 }) {
        SCOPED_TRACE("animated node " + std::to_string(animatedNode));
        testSkinnedPoints(
          nodes, R"([ { "joints": [ 2, 3 ], "inverseBindMatrices": 3 } ])", animatedNode);
    }
}

// A node between two joints that is no joint, and nodes with a scale or a matrix
TEST(GlTFSanityTests, SkinWithNodeBetweenJoints)
{
    const std::string nodes = R"([
        { "children": [ 1, 4 ] },
        { "children": [ 2 ], "scale": [ 1, 2, 3 ], "translation": [ 1, 0, 0 ] },
        { "children": [ 3 ], "rotation": [ 0.6, 0, 0, 0.8 ], "scale": [ 2, 1, 1 ] },
        { "matrix": [ 0, 2, 0, 0, -1, 0, 0, 0, 0, 0, 1, 0, 0, 2, 0, 1 ] },
        { "mesh": 0, "skin": 0 } ])";
    for (int animatedNode : { -1, 1, 2 }) {
        SCOPED_TRACE("animated node " + std::to_string(animatedNode));
        testSkinnedPoints(
          nodes, R"([ { "joints": [ 1, 3 ], "inverseBindMatrices": 3 } ])", animatedNode);
    }
}

// glTF ignores the transforms of the node with the skinned mesh and of the nodes above it
TEST(GlTFSanityTests, SkinIgnoresTransformOfMeshNode)
{
    testSkinnedPoints(R"([
        { "children": [ 1, 3 ] },
        { "children": [ 2 ], "translation": [ 1, 0, 0 ] },
        { "translation": [ 0, 1, 0 ] },
        { "children": [ 4 ], "translation": [ 5, 0, 0 ] },
        { "mesh": 0, "skin": 0, "rotation": [ 0.6, 0, 0, 0.8 ], "translation": [ 0, 7, 0 ] } ])",
                      R"([ { "joints": [ 1, 2 ], "inverseBindMatrices": 3 } ])",
                      -1);
}

// Without inverse bind matrices, they are the identity
TEST(GlTFSanityTests, SkinWithoutInverseBindMatrices)
{
    testSkinnedPoints(R"([
        { "children": [ 1, 3 ] },
        { "children": [ 2 ], "translation": [ 1, 0, 0 ] },
        { "rotation": [ 0, 0, 0.8, 0.6 ], "translation": [ 0, 1, 0 ] },
        { "mesh": 0, "skin": 0 } ])",
                      R"([ { "joints": [ 1, 2 ] } ])",
                      -1);
}

// A skin can have more inverse bind matrices than joints
TEST(GlTFSanityTests, SkinWithMoreInverseBindMatricesThanJoints)
{
    testSkinnedPoints(R"([
        { "children": [ 1, 3 ] },
        { "children": [ 2 ], "translation": [ 1, 0, 0 ] },
        { "translation": [ 0, 1, 0 ] },
        { "mesh": 0, "skin": 0 } ])",
                      R"([ { "joints": [ 1, 2 ], "inverseBindMatrices": 6 } ])",
                      -1);
}

// Two skins share joints and a mesh. The second one lists a child before its parent.
TEST(GlTFSanityTests, SkinsWithSharedJoints)
{
    const std::string nodes = R"([
        { "children": [ 1, 4, 5 ], "rotation": [ 0.6, 0, 0, 0.8 ] },
        { "children": [ 2 ], "translation": [ 1, 0, 0 ] },
        { "children": [ 3 ], "translation": [ 0, 1, 0 ] },
        { "rotation": [ 0, 0, 0.8, 0.6 ], "translation": [ 0, 2, 0 ] },
        { "mesh": 0, "skin": 0 },
        { "mesh": 0, "skin": 1 } ])";
    for (int animatedNode : { -1, 2 }) {
        SCOPED_TRACE("animated node " + std::to_string(animatedNode));
        testSkinnedPoints(nodes,
                          R"([ { "joints": [ 1, 2 ], "inverseBindMatrices": 3 },
                               { "joints": [ 3, 2 ], "inverseBindMatrices": 3 } ])",
                          animatedNode);
    }
}

// offsetX spaces the triangles apart so all three stay visible instead of depth-culling
// each other when stacked at the same position.
static void
addAsmMaterialWithTranslucency(const UsdStageRefPtr& stage,
                               const std::string& name,
                               const GfVec3f& baseColor,
                               float translucency,
                               float offsetX)
{
    SdfPath meshPath = SdfPath("/" + name + "Mesh");
    UsdGeomMesh mesh = UsdGeomMesh::Define(stage, meshPath);
    mesh.CreatePointsAttr(
      VtValue(VtVec3fArray{ { 0.0f, 0.0f, 0.0f }, { 1.0f, 0.0f, 0.0f }, { 0.0f, 1.0f, 0.0f } }));
    mesh.CreateFaceVertexCountsAttr(VtValue(VtIntArray{ 3 }));
    mesh.CreateFaceVertexIndicesAttr(VtValue(VtIntArray{ 0, 1, 2 }));
    UsdGeomXformable(mesh).AddTranslateOp().Set(GfVec3d(offsetX, 0.0, 0.0));

    SdfPath materialPath = SdfPath("/" + name + "Material");
    UsdShadeMaterial material = UsdShadeMaterial::Define(stage, materialPath);

    SdfPath asmShaderPath = materialPath.AppendChild(TfToken("ASM"));
    UsdShadeShader asmShader = UsdShadeShader::Define(stage, asmShaderPath);
    asmShader.CreateIdAttr(VtValue(AdobeTokens->adobeStandardMaterial));
    asmShader.CreateInput(AsmTokens->baseColor, SdfValueTypeNames->Color3f).Set(baseColor);
    asmShader.CreateInput(AsmTokens->translucency, SdfValueTypeNames->Float).Set(translucency);
    UsdShadeOutput asmSurfaceOutput =
      asmShader.CreateOutput(TfToken("surface"), SdfValueTypeNames->Token);

    UsdShadeOutput materialSurfaceOutput = material.CreateSurfaceOutput(AdobeTokens->adobe);
    materialSurfaceOutput.ConnectToSource(asmSurfaceOutput);

    UsdShadeMaterialBindingAPI::Apply(mesh.GetPrim()).Bind(material);
}

// A negligible transmission input (present but ~0) must leave baseColor untouched; a real one
// should still blend it. Only meaningful on the native OpenPBR export path.
TEST(GlTFSanityTests, ExportOpenPbrNegligibleTransmission)
{
    if (!adobe::usd::isNativeOpenPbrProcessingEnabled()) {
        GTEST_SKIP() << "transmission_weight is only read on the native OpenPBR export path";
    }

    UsdStageRefPtr stage = UsdStage::CreateInMemory();
    const GfVec3f baseColor(1.0f, 0.2158f, 0.0f);

    addAsmMaterialWithTranslucency(stage, "Zero", baseColor, 0.0f, 0.0f);
    // Below the 0.001 negligible-weight threshold used in gltfExport.cpp.
    addAsmMaterialWithTranslucency(stage, "Negligible", baseColor, 0.0005f, 1.5f);
    addAsmMaterialWithTranslucency(stage, "Active", baseColor, 0.5f, 3.0f);

    std::string outPath = assetDir + "ExportOpenPbrNegligibleTransmission_out.gltf";
    stage->Export(outPath);

    nlohmann::json gltf = parseExportedGltf(outPath);
    ASSERT_FALSE(gltf.is_null()) << "Could not parse exported GLTF: " << outPath;

    nlohmann::json zero = getBaseColorFactor(gltf, "ZeroMaterial");
    ASSERT_FALSE(zero.is_null()) << "ZeroMaterial baseColorFactor not found";
    EXPECT_NEAR(zero[0].get<double>(), 1.0, 1e-4)
      << "Zero transmission should not change baseColor";
    EXPECT_NEAR(zero[1].get<double>(), 0.2158, 1e-4);
    EXPECT_NEAR(zero[2].get<double>(), 0.0, 1e-4);

    nlohmann::json negligible = getBaseColorFactor(gltf, "NegligibleMaterial");
    ASSERT_FALSE(negligible.is_null()) << "NegligibleMaterial baseColorFactor not found";
    EXPECT_NEAR(negligible[0].get<double>(), 1.0, 1e-4)
      << "Below-threshold transmission should not change baseColor";
    EXPECT_NEAR(negligible[1].get<double>(), 0.2158, 1e-4);
    EXPECT_NEAR(negligible[2].get<double>(), 0.0, 1e-4);

    // A genuinely active transmission weight should still blend baseColor toward the target
    // (white, by default), so it must differ from the unmodified source color. This guards
    // against a fix that skips the blend unconditionally instead of only when negligible.
    nlohmann::json active = getBaseColorFactor(gltf, "ActiveMaterial");
    ASSERT_FALSE(active.is_null()) << "ActiveMaterial baseColorFactor not found";
    EXPECT_GT(active[2].get<double>(), 1e-3) << "Active transmission should blend baseColor";
}

namespace {

// Create (and clean) a canonicalized temp working directory. Canonical form matters on
// macOS, where temp_directory_path() returns a /var symlink.
std::filesystem::path
makeCanonicalTempWorkDir(const std::string& name)
{
    namespace fs = std::filesystem;
    fs::path workDir = fs::temp_directory_path() / name;
    std::error_code ec;
    fs::remove_all(workDir, ec);
    fs::create_directories(workDir);
    return fs::canonical(workDir);
}

// Append a little-endian uint32.
void
appendU32(std::string& out, uint32_t v)
{
    out.push_back(static_cast<char>(v & 0xFF));
    out.push_back(static_cast<char>((v >> 8) & 0xFF));
    out.push_back(static_cast<char>((v >> 16) & 0xFF));
    out.push_back(static_cast<char>((v >> 24) & 0xFF));
}

// Assemble a GLB container around a JSON chunk (and optional BIN chunk) following the
// glTF 2.0 framing: 12-byte header + JSON chunk + optional BIN chunk, each 4-byte aligned
// (JSON padded with spaces, BIN with zeros). Lets tests craft both valid and malformed GLBs.
std::string
makeGlb(const std::string& json, const std::string& bin = std::string())
{
    std::string jsonChunk = json;
    while (jsonChunk.size() % 4 != 0)
        jsonChunk.push_back(' ');
    std::string binChunk = bin;
    while (binChunk.size() % 4 != 0)
        binChunk.push_back('\0');

    uint32_t totalLen = 12 + 8 + static_cast<uint32_t>(jsonChunk.size());
    if (!bin.empty())
        totalLen += 8 + static_cast<uint32_t>(binChunk.size());

    std::string glb;
    appendU32(glb, 0x46546C67);                              // magic 'glTF'
    appendU32(glb, 2);                                       // version 2
    appendU32(glb, totalLen);                                // total length
    appendU32(glb, static_cast<uint32_t>(jsonChunk.size())); // JSON chunk length
    appendU32(glb, 0x4E4F534A);                              // chunk type 'JSON'
    glb += jsonChunk;
    if (!bin.empty()) {
        appendU32(glb, static_cast<uint32_t>(binChunk.size())); // BIN chunk length
        appendU32(glb, 0x004E4942);                             // chunk type 'BIN\0'
        glb += binChunk;
    }
    return glb;
}

} // namespace

// A truncated or tiny .glb must be rejected before the GLB header is dereferenced. Each
// non-empty case starts with the magic "glTF" so it passes the magic check and would, without
// the size guard, over-read while reading the JSON chunk length at bytes 12-15 (the 4-byte
// case is the reported proof of concept). Every size must fail to open with no out-of-bounds
// read — run under Guard Malloc / a sanitizer to catch a regression of the missing guard.
TEST(GlTFSanityTests, RejectTinyGlbBuffers)
{
    namespace fs = std::filesystem;
    const fs::path workDir = makeCanonicalTempWorkDir("usdGltfTests-tiny-glb");

    const std::string magic = "glTF";
    const std::vector<std::string> cases = {
        std::string(),                 // 0 bytes
        magic,                         // 4 bytes (proof of concept)
        magic + std::string(11, '\0'), // 15 bytes
        magic + std::string(15, '\0'), // 19 bytes (one short of the 20-byte minimum)
    };
    for (const std::string& bytes : cases) {
        const fs::path glbPath = workDir / ("tiny_" + std::to_string(bytes.size()) + ".glb");
        ASSERT_TRUE(writeBytes(glbPath, bytes));
        UsdStageRefPtr stage = openAssetStage(glbPath.string());
        EXPECT_FALSE(stage) << "Tiny GLB of " << bytes.size() << " bytes must not produce a stage.";
    }

    std::error_code ec;
    fs::remove_all(workDir, ec);
}

// The warning about a file that cannot be parsed says why.
TEST(GlTFSanityTests, ParserErrorIsReported)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeFile(tmp.path / "missing.gltf", R"({
        "asset": { "version": "2.0" },
        "buffers": [ { "uri": "missing.bin", "byteLength": 36 } ]
    })");
    UsdDiagnosticDelegate diagnostics;
    EXPECT_FALSE(openAssetStage((tmp.path / "missing.gltf").string()));

    bool named = false;
    for (const std::string& warning : diagnostics.GetWarnings()) {
        named |= warning.find("missing.bin") != std::string::npos;
    }
    EXPECT_TRUE(named);
}

// A GLB whose buffers[].byteLength is not a parseable number must fail cleanly rather than
// letting std::stoul throw out of the (handler-free) read path and call std::terminate.
TEST(GlTFSanityTests, RejectMalformedByteLength)
{
    namespace fs = std::filesystem;
    const fs::path workDir = makeCanonicalTempWorkDir("usdGltfTests-bad-bytelength");

    const std::vector<std::string> jsons = {
        R"({"asset":{"version":"2.0"},"buffers":[{"byteLength":"abc"}]})", // non-numeric
        R"({"asset":{"version":"2.0"},"buffers":[{"byteLength":99999999999999999999999999999999}]})", // overflow
    };
    for (size_t i = 0; i < jsons.size(); ++i) {
        // A non-empty BIN chunk makes the validator reach the byteLength parse branch.
        const std::string glb = makeGlb(jsons[i], std::string(4, '\0'));
        const fs::path glbPath = workDir / ("bad_bytelength_" + std::to_string(i) + ".glb");
        ASSERT_TRUE(writeBytes(glbPath, glb));
        UsdStageRefPtr stage = openAssetStage(glbPath.string());
        EXPECT_FALSE(stage) << "GLB with malformed byteLength must not produce a stage.";
    }

    std::error_code ec;
    fs::remove_all(workDir, ec);
}

// A GLB whose declared JSON chunk length far exceeds the file must be rejected before the JSON
// chunk is materialized. The header is well-formed (valid magic) but bytes 12-15 claim a ~4 GB
// JSON chunk while only a handful of real bytes follow. Without the explicit jsonChunkLength
// bound the loader hands this tiny buffer to tinygltf as if a multi-gigabyte JSON chunk were
// present, over-reading far past the allocation — a crash under the Guard Malloc security suite.
// preValidateGLB must reject it so the loader returns cleanly with no stage and no over-read.
TEST(GlTFSanityTests, RejectJsonChunkLengthExceedingBuffer)
{
    namespace fs = std::filesystem;
    const fs::path workDir = makeCanonicalTempWorkDir("usdGltfTests-json-overrun");

    // Assembled by hand (not makeGlb) so the declared JSON chunk length can disagree with the
    // bytes that actually follow — the whole point of the test.
    const std::string jsonPayload = R"({"asset":{"version":"2.0"}})";
    std::string glb;
    appendU32(glb, 0x46546C67);                                         // magic 'glTF'
    appendU32(glb, 2);                                                  // version 2
    appendU32(glb, 12 + 8 + static_cast<uint32_t>(jsonPayload.size())); // (honest) total length
    appendU32(glb, 0xFFFFFF00); // forged JSON chunk length (~4 GB, far beyond the file)
    appendU32(glb, 0x4E4F534A); // chunk type 'JSON'
    glb += jsonPayload;         // only a few real bytes actually follow the header

    const fs::path glbPath = workDir / "json_overrun.glb";
    ASSERT_TRUE(writeBytes(glbPath, glb));
    UsdStageRefPtr stage = openAssetStage(glbPath.string());
    EXPECT_FALSE(stage) << "GLB whose JSON chunk length exceeds the file must not produce a stage.";

    std::error_code ec;
    fs::remove_all(workDir, ec);
}

// A buffers[].byteLength above UINT32_MAX parses without throwing (std::stoul returns a 64-bit
// unsigned long, so it is not std::out_of_range) and, before the fix, was silently truncated by
// static_cast<uint32_t>. A forged value like 2^32 + N truncates to N and can be crafted to match
// the real BIN chunk size, slipping past the size-mismatch (sizeDiff) guard. The loader must
// reject an out-of-range byteLength outright rather than truncate-and-accept it.
TEST(GlTFSanityTests, RejectOversizedByteLength)
{
    namespace fs = std::filesystem;
    const fs::path workDir = makeCanonicalTempWorkDir("usdGltfTests-oversized-bytelength");

    // 2^32 + 4 == 4294967300; truncated to uint32_t this is 4, matching the 4-byte BIN chunk
    // below — so without the explicit range check it would sail through the sizeDiff guard.
    const std::string json = R"({"asset":{"version":"2.0"},"buffers":[{"byteLength":4294967300}]})";
    const std::string glb = makeGlb(json, std::string(4, '\0'));
    const fs::path glbPath = workDir / "oversized_bytelength.glb";
    ASSERT_TRUE(writeBytes(glbPath, glb));

    UsdStageRefPtr stage = openAssetStage(glbPath.string());
    EXPECT_FALSE(stage) << "GLB with byteLength exceeding UINT32_MAX must not produce a stage.";

    std::error_code ec;
    fs::remove_all(workDir, ec);
}

// Regression: a real, spec-valid GLB (with a numeric buffers.byteLength) still loads — the
// size guard and byteLength parse must not reject valid input. Round-trips a known-good glTF
// through the GLB writer and re-opens the self-contained result.
TEST(GlTFSanityTests, ValidGlbRoundTripStillLoads)
{
    namespace fs = std::filesystem;
    UsdStageRefPtr src = openAssetStage(assetDir + "SanityCube.gltf");
    ASSERT_TRUE(src) << "Failed to open SanityCube.gltf";

    const fs::path workDir = makeCanonicalTempWorkDir("usdGltfTests-valid-glb");
    const fs::path glbPath = workDir / "SanityCube.glb";
    ASSERT_TRUE(src->Export(glbPath.string())) << "Failed to export GLB";

    UsdStageRefPtr reopened = openAssetStage(glbPath.string());
    EXPECT_TRUE(reopened) << "Valid GLB must still load after pre-validation.";

    std::error_code ec;
    fs::remove_all(workDir, ec);
}

// --- KHR_materials_pbrSpecularGlossiness conversion ----------------------------------------
// The importer converts specular-glossiness materials to metallic-roughness by combining the
// diffuse and specular-glossiness textures into new "specgloss-diffuse" and "specgloss-mr"
// textures. These tests cover diffuse and specular-glossiness textures of different sizes.

namespace {

const std::string kSpecGlossTextures = R"("textures": [ { "source": 0 }, { "source": 1 } ])";

// Writes a glTF with one triangle per material, and returns its path. materials are the material
// JSON objects. textures declares the textures, and optionally samplers, whose images 0 and 1 are
// diffuse.png and specgloss.png in dir, which the caller writes.
std::filesystem::path
writeSpecGlossMaterialsGltf(const std::filesystem::path& dir,
                            const std::vector<std::string>& materials,
                            const std::string& textures = kSpecGlossTextures)
{
    std::string primitives;
    std::string materialList;
    for (size_t i = 0; i < materials.size(); ++i) {
        const std::string separator = i == 0 ? "" : ", ";
        primitives += separator + R"({ "attributes": { "POSITION": 0 }, "material": )" +
                      std::to_string(i) + " }";
        materialList += separator + materials[i];
    }
    const std::string gltf = R"({
        "asset": { "version": "2.0" },
        "extensionsUsed": [ "KHR_materials_pbrSpecularGlossiness", "KHR_texture_transform" ],
        "buffers": [ { "byteLength": 36,
            "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAA" } ],
        "bufferViews": [ { "buffer": 0, "byteLength": 36 } ],
        "accessors": [ { "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                         "min": [ 0, 0, 0 ], "max": [ 1, 1, 0 ] } ],
        "meshes": [ { "primitives": [ )" +
                             primitives + R"( ] } ],
        "nodes": [ { "mesh": 0 } ],
        "scenes": [ { "nodes": [ 0 ] } ],
        "scene": 0,
        "images": [ { "uri": "diffuse.png" }, { "uri": "specgloss.png" } ],
        )" + textures + R"(,
        "materials": [ )" + materialList +
                             R"( ]
    })";
    const std::filesystem::path gltfPath = dir / "specgloss.gltf";
    writeFile(gltfPath, gltf);
    return gltfPath;
}

// Returns the JSON object of a specular-glossiness material. specGlossProperties is the body of
// its KHR_materials_pbrSpecularGlossiness extension, and materialProperties optionally adds
// material properties, each followed by a comma.
std::string
specGlossMaterial(const std::string& name,
                  const std::string& specGlossProperties,
                  const std::string& materialProperties = "")
{
    return R"({ "name": ")" + name + R"(", )" + materialProperties +
           R"( "extensions": { "KHR_materials_pbrSpecularGlossiness": { )" + specGlossProperties +
           " } } }";
}

// Writes a glTF with a single specular-glossiness material named SpecGloss, and returns its path.
std::filesystem::path
writeSpecGlossMaterialGltf(const std::filesystem::path& dir,
                           const std::string& specGlossProperties,
                           const std::string& materialProperties = "")
{
    return writeSpecGlossMaterialsGltf(
      dir, { specGlossMaterial("SpecGloss", specGlossProperties, materialProperties) });
}

// Writes the uniform diffuse and specular-glossiness images of the given sizes used by the
// spec-gloss tests. The diffuse image is opaque unless diffuseAlpha is given.
void
writeSpecGlossImages(const std::filesystem::path& dir,
                     int diffuseSize,
                     int specGlossSize,
                     float diffuseAlpha = 1.0f)
{
    writeSolidPng(
      dir / "diffuse.png", diffuseSize, diffuseSize, GfVec4f(0.5f, 0.4f, 0.3f, diffuseAlpha));
    writeSolidPng(
      dir / "specgloss.png", specGlossSize, specGlossSize, GfVec4f(0.9f, 0.8f, 0.7f, 0.25f));
}

// Writes a glTF with a specular-glossiness material made of uniform diffuse and
// specular-glossiness textures of the given sizes, and returns its path. specGlossTextureProperties
// optionally adds properties to the specularGlossinessTexture texture info.
std::filesystem::path
writeSpecGlossGltf(const std::filesystem::path& dir,
                   int diffuseSize,
                   int specGlossSize,
                   const std::string& specGlossTextureProperties = "")
{
    writeSpecGlossImages(dir, diffuseSize, specGlossSize);
    return writeSpecGlossMaterialGltf(dir,
                                      R"("diffuseTexture": { "index": 0 },
                                         "specularGlossinessTexture": { "index": 1 )" +
                                        specGlossTextureProperties + " }");
}

// Returns the first UsdUVTexture under root whose file asset path contains nameFragment, and its
// file asset path.
UsdShadeShader
findStageTexture(const UsdStageRefPtr& stage,
                 const std::string& nameFragment,
                 SdfAssetPath* assetPathOut = nullptr,
                 const SdfPath& root = SdfPath::AbsoluteRootPath())
{
    for (const UsdPrim& prim : stage->Traverse()) {
        UsdShadeShader shader(prim);
        TfToken id;
        if (!prim.GetPath().HasPrefix(root) || !shader || !shader.GetShaderId(&id) ||
            id != TfToken("UsdUVTexture")) {
            continue;
        }
        UsdShadeInput fileInput = shader.GetInput(TfToken("file"));
        SdfAssetPath assetPath;
        if (fileInput && fileInput.Get(&assetPath) &&
            assetPath.GetAssetPath().find(nameFragment) != std::string::npos) {
            if (assetPathOut) {
                *assetPathOut = assetPath;
            }
            return shader;
        }
    }
    return UsdShadeShader();
}

// Decodes the texture of the first UsdUVTexture under root whose file asset path contains
// nameFragment.
bool
readStageTexture(const UsdStageRefPtr& stage,
                 const std::string& nameFragment,
                 adobe::usd::Image& image,
                 const SdfPath& root = SdfPath::AbsoluteRootPath())
{
    SdfAssetPath assetPath;
    if (!findStageTexture(stage, nameFragment, &assetPath, root)) {
        return false;
    }
    std::shared_ptr<ArAsset> asset =
      ArGetResolver().OpenAsset(ArResolvedPath(assetPath.GetResolvedPath()));
    std::shared_ptr<const char> buffer = asset ? asset->GetBuffer() : nullptr;
    if (!buffer) {
        return false;
    }
    adobe::usd::ImageAsset imageAsset;
    imageAsset.format = adobe::usd::ImageFormatPng;
    imageAsset.image.assign(buffer.get(), buffer.get() + asset->GetSize());
    return image.read(imageAsset);
}

struct SpecGlossResult
{
    adobe::usd::Image diffuse;
    adobe::usd::Image metallicRoughness;
};

// Imports a spec-gloss glTF with the given texture sizes and decodes the converted textures.
void
importSpecGloss(int diffuseSize, int specGlossSize, SpecGlossResult& result)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    UsdStageRefPtr stage =
      openAssetStage(writeSpecGlossGltf(tmp.path, diffuseSize, specGlossSize).string());
    ASSERT_TRUE(stage);
    ASSERT_TRUE(readStageTexture(stage, "specgloss-diffuse", result.diffuse))
      << "converted diffuse texture is missing";
    ASSERT_TRUE(readStageTexture(stage, "specgloss-mr", result.metallicRoughness))
      << "converted metallic-roughness texture is missing; the specular-glossiness texture was "
         "dropped";
}

// Each converted texture has the size of the source it is mostly derived from, and since the
// sources are uniform, its pixels match the result of converting same-size sources.
void
checkMismatchedSpecGloss(int diffuseSize, int specGlossSize)
{
    SpecGlossResult reference;
    importSpecGloss(4, 4, reference);
    if (::testing::Test::HasFatalFailure()) {
        return;
    }
    SpecGlossResult result;
    importSpecGloss(diffuseSize, specGlossSize, result);
    if (::testing::Test::HasFatalFailure()) {
        return;
    }

    EXPECT_EQ(result.diffuse.width, diffuseSize);
    EXPECT_EQ(result.diffuse.height, diffuseSize);
    EXPECT_EQ(result.metallicRoughness.width, specGlossSize);
    EXPECT_EQ(result.metallicRoughness.height, specGlossSize);

    // A specular color this bright is metallic, and roughness is 1 - glossiness
    const float* referenceMr = reference.metallicRoughness.pixels.data();
    EXPECT_NEAR(referenceMr[1], 0.75f, 1.0f / 255.0f);
    EXPECT_GT(referenceMr[2], 0.1f);

    // Allow for 8 bit quantization of the converted textures
    constexpr float tolerance = 1.5f / 255.0f;
    for (const auto& [image, referenceImage] :
         { std::pair(&result.diffuse, &reference.diffuse),
           std::pair(&result.metallicRoughness, &reference.metallicRoughness) }) {
        ASSERT_EQ(image->channels, referenceImage->channels);
        const size_t valueCount = image->pixels.size();
        for (size_t i = 0; i < valueCount; ++i) {
            ASSERT_NEAR(image->pixels[i], referenceImage->pixels[i % image->channels], tolerance)
              << "value " << i;
        }
    }
}

} // namespace

TEST(GlTFSanityTests, SpecGlossDiffuseLargerThanSpecGloss)
{
    checkMismatchedSpecGloss(8, 4);
}

TEST(GlTFSanityTests, SpecGlossSpecGlossLargerThanDiffuse)
{
    checkMismatchedSpecGloss(4, 8);
}

// Diffuse and specular-glossiness textures mapped with different texture coordinates can't be
// combined texel by texel, so the specular-glossiness texture is dropped instead.
TEST(GlTFSanityTests, SpecGlossDifferentTexCoordsDropsSpecGloss)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    UsdStageRefPtr stage =
      openAssetStage(writeSpecGlossGltf(tmp.path, 8, 4, R"(, "texCoord": 1)").string());
    ASSERT_TRUE(stage);
    adobe::usd::Image image;
    EXPECT_FALSE(readStageTexture(stage, "specgloss-mr", image));
    EXPECT_FALSE(readStageTexture(stage, "specgloss-diffuse", image));
    EXPECT_TRUE(readStageTexture(stage, "diffuse", image)) << "the diffuse texture must be kept";
}

// The same applies to textures using the same texture coordinates with different
// KHR_texture_transform values, which must be read from each texture's own texture info.
TEST(GlTFSanityTests, SpecGlossDifferentTextureTransformsDropsSpecGloss)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    UsdStageRefPtr stage = openAssetStage(
      writeSpecGlossGltf(
        tmp.path, 8, 4, R"(, "extensions": { "KHR_texture_transform": { "offset": [ 0.5, 0 ] } })")
        .string());
    ASSERT_TRUE(stage);
    adobe::usd::Image image;
    EXPECT_FALSE(readStageTexture(stage, "specgloss-mr", image));
    EXPECT_FALSE(readStageTexture(stage, "specgloss-diffuse", image));
    EXPECT_TRUE(readStageTexture(stage, "diffuse", image)) << "the diffuse texture must be kept";
}

namespace {

struct KhrTextureTransform
{
    GfVec2f offset{ 0.0f };
    float rotation = 0.0f;
    GfVec2f scale{ 1.0f };
};

// The KHR_texture_transform mapping as the Khronos reference viewer implements it, in glTF's
// upper-left texture space: tc = offset + Rk(rotation)·S(scale)·uv with
// Rk(a) = [[cos a, sin a], [-sin a, cos a]].
GfVec2f
evalKhrTextureTransform(const KhrTextureTransform& t, const GfVec2f& uv)
{
    const double c = std::cos(t.rotation);
    const double s = std::sin(t.rotation);
    const double x = t.scale[0] * uv[0];
    const double y = t.scale[1] * uv[1];
    return GfVec2f(static_cast<float>(t.offset[0] + c * x + s * y),
                   static_cast<float>(t.offset[1] - s * x + c * y));
}

// The texture lookup USD must compute for st = (u, 1 - v) so it samples the same texel as glTF
// does for (u, v); USD textures have a lower-left origin.
UvMapping
khrMappingInUsdSpace(const KhrTextureTransform& t)
{
    return [t](const GfVec2f& st) {
        const GfVec2f tc = evalKhrTextureTransform(t, GfVec2f(st[0], 1.0f - st[1]));
        return GfVec2f(tc[0], 1.0f - tc[1]);
    };
}

std::string
khrTextureTransformJson(const KhrTextureTransform& t)
{
    return TfStringPrintf(
      R"({ "offset": [ %.9g, %.9g ], "rotation": %.9g, "scale": [ %.9g, %.9g ] })",
      t.offset[0],
      t.offset[1],
      t.rotation,
      t.scale[0],
      t.scale[1]);
}

} // namespace

// The transforms of the Khronos TextureTransformTest sample. The mesh import flips V, so the
// imported UsdTransform2d values differ from the KHR values but must sample the same texels, and
// exporting must restore the KHR values.
TEST(GlTFSanityTests, TextureTransformsMatchKhrConvention)
{
    using namespace adobe::usd;

    // The sample's rotation quad shows the unrotated arrow tip, at (0.778, 0.778), where its
    // "correct" marker sits, which pins the rotation direction of the reference mapping.
    const GfVec2f arrowTip = evalKhrTextureTransform({ GfVec2f(0.0f), 0.39269908f, GfVec2f(1.0f) },
                                                     GfVec2f(0.4209518f, 1.0162675f));
    EXPECT_TRUE(GfIsClose(arrowTip, GfVec2f(0.7778175f), 1e-5));

    const std::vector<std::pair<std::string, KhrTextureTransform>> cases = {
        { "OffsetU", { GfVec2f(0.5f, 0.0f), 0.0f, GfVec2f(1.0f) } },
        { "OffsetV", { GfVec2f(0.0f, 0.5f), 0.0f, GfVec2f(1.0f) } },
        { "OffsetUV", { GfVec2f(0.5f, 0.5f), 0.0f, GfVec2f(1.0f) } },
        { "Rotation", { GfVec2f(0.0f), 0.39269908f, GfVec2f(1.0f) } },
        { "Scale", { GfVec2f(0.0f), 0.0f, GfVec2f(1.5f) } },
        { "All", { GfVec2f(-0.2f, -0.1f), 0.3f, GfVec2f(1.5f) } },
    };
    for (const auto& [name, transform] : cases) {
        SCOPED_TRACE(name);
        ScopedTempDir tmp;
        ASSERT_FALSE(tmp.path.empty());
        writeSpecGlossImages(tmp.path, 4, 4);
        const std::string material =
          R"({ "name": "Transform", "pbrMetallicRoughness": { "baseColorTexture": { "index": 0,
                 "extensions": { "KHR_texture_transform": )" +
          khrTextureTransformJson(transform) + " } } } }";
        UsdStageRefPtr stage =
          openAssetStage(writeSpecGlossMaterialsGltf(tmp.path, { material }).string());
        ASSERT_TRUE(stage);

        const UvMapping expected = khrMappingInUsdSpace(transform);
        UsdData imported;
        ASSERT_TRUE(readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), imported, "import"));
        const Input* input = findTexturedBaseColor(imported);
        ASSERT_TRUE(input);
        EXPECT_TRUE(assertSameUvMapping(expected, [&](const GfVec2f& uv) {
            return evalUsdTransform2d(uv, input->uvRotation, input->uvScale, input->uvTranslation);
        }));
        EXPECT_TRUE(assertUvTransformNodesMatch(stage->GetPseudoRoot(), expected));

        const auto output = tmp.path / "exported.gltf";
        ASSERT_TRUE(stage->Export(output.string()));
        const auto gltf = parseExportedGltf(output.string());
        ASSERT_FALSE(gltf.is_null());
        const auto& khr = gltf.at("materials")
                            .at(0)
                            .at("pbrMetallicRoughness")
                            .at("baseColorTexture")
                            .at("extensions")
                            .at("KHR_texture_transform");
        const auto offset = khr.value("offset", nlohmann::json::array({ 0.0, 0.0 }));
        const auto scale = khr.value("scale", nlohmann::json::array({ 1.0, 1.0 }));
        EXPECT_NEAR(offset.at(0).get<float>(), transform.offset[0], 1e-5f);
        EXPECT_NEAR(offset.at(1).get<float>(), transform.offset[1], 1e-5f);
        EXPECT_NEAR(khr.value("rotation", 0.0f), transform.rotation, 1e-5f);
        EXPECT_NEAR(scale.at(0).get<float>(), transform.scale[0], 1e-5f);
        EXPECT_NEAR(scale.at(1).get<float>(), transform.scale[1], 1e-5f);
    }
}

namespace {

// Returns the path of the prim that the given input of a shader is connected to, or an empty path.
SdfPath
connectedPrimPath(const UsdPrim& shaderPrim, const char* inputName)
{
    UsdShadeInput input = UsdShadeShader(shaderPrim).GetInput(TfToken(inputName));
    SdfPathVector sources;
    if (!input || !input.GetAttr().GetConnections(&sources) || sources.size() != 1) {
        return SdfPath();
    }
    return sources[0].GetPrimPath();
}

TfToken
shaderId(const UsdPrim& shaderPrim)
{
    TfToken id;
    UsdShadeShader(shaderPrim).GetShaderId(&id);
    return id;
}

} // namespace

// With writeGltfPbr, a glTF material is written as a MaterialX gltf_pbr network built from the
// glTF material: gltf_image lookups with the glTF factors, the KHR_texture_transform values in
// glTF's convention and the sampler, extensions on the matching gltf_pbr inputs, and no OpenPBR.
TEST(GlTFSanityTests, ImportWritesGltfPbrNetwork)
{
    using namespace adobe::usd;

    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeSpecGlossImages(tmp.path, 4, 4);
    const std::string material = R"({ "name": "Pbr", "alphaMode": "MASK", "alphaCutoff": 0.25,
        "pbrMetallicRoughness": {
            "baseColorFactor": [ 0.5, 0.25, 1.0, 0.75 ],
            "baseColorTexture": { "index": 0, "extensions": { "KHR_texture_transform": {
                "offset": [ 0.25, 0.5 ], "rotation": 0.5, "scale": [ 2, 3 ], "texCoord": 1 } } },
            "metallicFactor": 1, "roughnessFactor": 0.25,
            "metallicRoughnessTexture": { "index": 1 } },
        "normalTexture": { "index": 1, "scale": 0.5 },
        "extensions": { "KHR_materials_clearcoat": { "clearcoatFactor": 0.5,
            "clearcoatTexture": { "index": 1 } } } })";
    const std::string textures = R"("samplers": [ { "wrapS": 33071, "wrapT": 33648 } ],
        "textures": [ { "source": 0, "sampler": 0 }, { "source": 1 } ])";
    const std::string path = writeSpecGlossMaterialsGltf(tmp.path, { material }, textures).string();

    UsdStageRefPtr stage = openAssetStage(path, "writeGltfPbr=true");
    ASSERT_TRUE(stage);
    const SdfPath materialPath =
      stage->GetDefaultPrim().GetPath().AppendPath(SdfPath("Materials/Pbr"));
    const SdfPath graphPath = materialPath.AppendChild(TfToken("GltfPbr"));
    UsdShadeMaterial usdMaterial(stage->GetPrimAtPath(materialPath));
    ASSERT_TRUE(usdMaterial);
    EXPECT_FALSE(stage->GetPrimAtPath(materialPath.AppendChild(TfToken("OpenPBR"))));

    UsdShadeShader surface = usdMaterial.ComputeSurfaceSource({ TfToken("mtlx") });
    ASSERT_TRUE(surface);
    EXPECT_EQ(surface.GetPath(), graphPath.AppendChild(TfToken("GltfPbr")));
    EXPECT_EQ(shaderId(surface.GetPrim()), TfToken("ND_gltf_pbr_surfaceshader"));
    const UsdPrim surfacePrim = surface.GetPrim();

    // Base color and alpha come from one color4 lookup with the base color factor.
    const SdfPath baseImagePath = graphPath.AppendChild(TfToken("base_color_image"));
    EXPECT_EQ(connectedPrimPath(surfacePrim, "base_color"),
              graphPath.AppendChild(TfToken("base_color_rgb")));
    EXPECT_EQ(connectedPrimPath(
                stage->GetPrimAtPath(graphPath.AppendChild(TfToken("base_color_rgb"))), "in"),
              baseImagePath);
    EXPECT_EQ(connectedPrimPath(surfacePrim, "alpha"),
              graphPath.AppendChild(TfToken("alpha_channel")));
    int alphaMode = 0;
    EXPECT_TRUE(getShaderInput(surfacePrim, "alpha_mode", &alphaMode));
    EXPECT_EQ(alphaMode, 1);
    float alphaCutoff = 0.0f;
    EXPECT_TRUE(getShaderInput(surfacePrim, "alpha_cutoff", &alphaCutoff));
    EXPECT_FLOAT_EQ(alphaCutoff, 0.25f);

    const UsdPrim baseImage = stage->GetPrimAtPath(baseImagePath);
    EXPECT_EQ(shaderId(baseImage), TfToken("ND_gltf_image_color4_color4_1_0"));
    GfVec4f factor;
    EXPECT_TRUE(getShaderInput(baseImage, "factor", &factor));
    EXPECT_EQ(factor, GfVec4f(0.5f, 0.25f, 1.0f, 0.75f));
    UsdShadeInput fileInput = UsdShadeShader(baseImage).GetInput(TfToken("file"));
    SdfAssetPath file;
    EXPECT_TRUE(fileInput.Get(&file));
    EXPECT_NE(file.GetAssetPath().find("diffuse.png"), std::string::npos);
    EXPECT_EQ(fileInput.GetAttr().GetColorSpace(), TfToken("srgb_texture"));

    // KHR_texture_transform keeps glTF's values, with the rotation in degrees, and its texCoord
    // selects the second UV set.
    GfVec2f offset;
    GfVec2f scale;
    float rotate = 0.0f;
    int operationOrder = 1;
    EXPECT_TRUE(getShaderInput(baseImage, "offset", &offset));
    EXPECT_TRUE(getShaderInput(baseImage, "scale", &scale));
    EXPECT_TRUE(getShaderInput(baseImage, "rotate", &rotate));
    EXPECT_TRUE(getShaderInput(baseImage, "operationorder", &operationOrder));
    EXPECT_EQ(offset, GfVec2f(0.25f, 0.5f));
    EXPECT_EQ(scale, GfVec2f(2.0f, 3.0f));
    EXPECT_NEAR(rotate, 0.5 * rad2deg, 1e-4);
    EXPECT_EQ(operationOrder, 0);
    const SdfPath texcoordPath = connectedPrimPath(baseImage, "texcoord");
    EXPECT_EQ(texcoordPath, graphPath.AppendChild(TfToken("texCoordReader1")));
    std::string geomprop;
    EXPECT_TRUE(getShaderInput(stage->GetPrimAtPath(texcoordPath), "geomprop", &geomprop));
    EXPECT_EQ(geomprop, "st1");
    std::string uAddressMode;
    std::string vAddressMode;
    EXPECT_TRUE(getShaderInput(baseImage, "uaddressmode", &uAddressMode));
    EXPECT_TRUE(getShaderInput(baseImage, "vaddressmode", &vAddressMode));
    EXPECT_EQ(uAddressMode, "clamp");
    EXPECT_EQ(vAddressMode, "mirror");

    // Metallic (B) and roughness (G) of the metallic-roughness texture, scaled by their factors.
    const UsdPrim metallicChannel =
      stage->GetPrimAtPath(graphPath.AppendChild(TfToken("metallic_channel")));
    EXPECT_EQ(connectedPrimPath(surfacePrim, "metallic"), metallicChannel.GetPath());
    int index = -1;
    EXPECT_TRUE(getShaderInput(metallicChannel, "index", &index));
    EXPECT_EQ(index, 2);
    const UsdPrim roughnessFactor =
      stage->GetPrimAtPath(graphPath.AppendChild(TfToken("roughness_factor")));
    EXPECT_EQ(connectedPrimPath(surfacePrim, "roughness"), roughnessFactor.GetPath());
    float roughnessScale = 0.0f;
    EXPECT_TRUE(getShaderInput(roughnessFactor, "in2", &roughnessScale));
    EXPECT_FLOAT_EQ(roughnessScale, 0.25f);
    EXPECT_EQ(
      UsdShadeShader(stage->GetPrimAtPath(graphPath.AppendChild(TfToken("roughness_image"))))
        .GetInput(TfToken("file"))
        .GetAttr()
        .GetColorSpace(),
      TfToken("raw"));

    // The normal map scale goes to the normalmap node.
    const SdfPath normalMapPath = graphPath.AppendChild(TfToken("normal_normalmap"));
    EXPECT_EQ(connectedPrimPath(surfacePrim, "normal"), normalMapPath);
    float normalScale = 0.0f;
    EXPECT_TRUE(getShaderInput(stage->GetPrimAtPath(normalMapPath), "scale", &normalScale));
    EXPECT_FLOAT_EQ(normalScale, 0.5f);

    // KHR_materials_clearcoat maps to the clearcoat input.
    const UsdPrim clearcoatFactor =
      stage->GetPrimAtPath(graphPath.AppendChild(TfToken("clearcoat_factor")));
    EXPECT_EQ(connectedPrimPath(surfacePrim, "clearcoat"), clearcoatFactor.GetPath());
    EXPECT_EQ(connectedPrimPath(clearcoatFactor, "in1"),
              graphPath.AppendChild(TfToken("clearcoat_channel")));
    float clearcoatScale = 0.0f;
    EXPECT_TRUE(getShaderInput(clearcoatFactor, "in2", &clearcoatScale));
    EXPECT_FLOAT_EQ(clearcoatScale, 0.5f);
}

// Extension values without textures map to gltf_pbr inputs, and without writeGltfPbr the material
// keeps its OpenPBR network.
TEST(GlTFSanityTests, ImportWritesGltfPbrExtensionValues)
{
    using namespace adobe::usd;

    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeSpecGlossImages(tmp.path, 4, 4);
    const std::string material = R"({ "name": "Glass", "emissiveFactor": [ 1, 0.5, 0.25 ],
        "extensions": {
            "KHR_materials_emissive_strength": { "emissiveStrength": 4 },
            "KHR_materials_ior": { "ior": 1.4 },
            "KHR_materials_transmission": { "transmissionFactor": 1 },
            "KHR_materials_volume": { "thicknessFactor": 0.5, "attenuationDistance": 2,
                                      "attenuationColor": [ 0.5, 0.75, 1 ] } } })";
    const std::string path = writeSpecGlossMaterialsGltf(tmp.path, { material }).string();

    UsdStageRefPtr stage = openAssetStage(path, "writeGltfPbr=true");
    ASSERT_TRUE(stage);
    const SdfPath materialPath =
      stage->GetDefaultPrim().GetPath().AppendPath(SdfPath("Materials/Glass"));
    const UsdPrim surface =
      stage->GetPrimAtPath(materialPath.AppendPath(SdfPath("GltfPbr/GltfPbr")));
    ASSERT_TRUE(surface);

    GfVec3f emissive;
    float emissiveStrength = 0.0f;
    float ior = 0.0f;
    float transmission = 0.0f;
    float thickness = 0.0f;
    float attenuationDistance = 0.0f;
    GfVec3f attenuationColor;
    EXPECT_TRUE(getShaderInput(surface, "emissive", &emissive));
    EXPECT_TRUE(getShaderInput(surface, "emissive_strength", &emissiveStrength));
    EXPECT_TRUE(getShaderInput(surface, "ior", &ior));
    EXPECT_TRUE(getShaderInput(surface, "transmission", &transmission));
    EXPECT_TRUE(getShaderInput(surface, "thickness", &thickness));
    EXPECT_TRUE(getShaderInput(surface, "attenuation_distance", &attenuationDistance));
    EXPECT_TRUE(getShaderInput(surface, "attenuation_color", &attenuationColor));
    EXPECT_EQ(emissive, GfVec3f(1.0f, 0.5f, 0.25f));
    EXPECT_FLOAT_EQ(emissiveStrength, 4.0f);
    EXPECT_FLOAT_EQ(ior, 1.4f);
    EXPECT_FLOAT_EQ(transmission, 1.0f);
    EXPECT_FLOAT_EQ(thickness, 0.5f);
    EXPECT_FLOAT_EQ(attenuationDistance, 2.0f);
    EXPECT_EQ(attenuationColor, GfVec3f(0.5f, 0.75f, 1.0f));

    UsdStageRefPtr openPbrStage = openAssetStage(path, "writeGltfPbr=false&writeOpenPBR=true");
    ASSERT_TRUE(openPbrStage);
    EXPECT_FALSE(openPbrStage->GetPrimAtPath(materialPath.AppendChild(TfToken("GltfPbr"))));
    EXPECT_TRUE(getOpenPbrSurfacePrim(openPbrStage, materialPath.GetString()));
}

// With writeGltfPbr, COLOR_0 multiplies the gltf_pbr base color, and its alpha multiplies the
// alpha unless the material is opaque, through the displayColor and displayOpacity primvars.
// Materials of primitives without COLOR_0 are not multiplied.
TEST(GlTFSanityTests, ImportWritesGltfPbrVertexColor)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    const float data[] = { 0, 0, 0, 1,    0, 0, 0, 1,    0,               // POSITION
                           1, 0, 0, 0.5f, 0, 1, 0, 0.5f, 0, 0, 1, 0.5f }; // COLOR_0
    writeFile(tmp.path / "vertex_color.bin",
              std::string(reinterpret_cast<const char*>(data), sizeof(data)));
    writeFile(tmp.path / "vertex_color.gltf", R"({
        "asset": { "version": "2.0" },
        "buffers": [ { "uri": "vertex_color.bin", "byteLength": 84 } ],
        "bufferViews": [ { "buffer": 0, "byteLength": 36 },
                         { "buffer": 0, "byteOffset": 36, "byteLength": 48 } ],
        "accessors": [ { "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                         "min": [ 0, 0, 0 ], "max": [ 1, 1, 0 ] },
                       { "bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC4" } ],
        "materials": [ { "name": "Blend", "alphaMode": "BLEND",
                         "pbrMetallicRoughness": { "baseColorFactor": [ 0.5, 0.5, 0.5, 0.75 ] } },
                       { "name": "Opaque" },
                       { "name": "Plain", "alphaMode": "BLEND" } ],
        "meshes": [ { "primitives": [
            { "attributes": { "POSITION": 0, "COLOR_0": 1 }, "material": 0 },
            { "attributes": { "POSITION": 0, "COLOR_0": 1 }, "material": 1 },
            { "attributes": { "POSITION": 0 }, "material": 2 } ] } ],
        "nodes": [ { "mesh": 0 } ],
        "scenes": [ { "nodes": [ 0 ] } ],
        "scene": 0
    })");
    UsdStageRefPtr stage =
      openAssetStage((tmp.path / "vertex_color.gltf").string(), "writeGltfPbr=true");
    ASSERT_TRUE(stage);
    const SdfPath materialsPath =
      stage->GetDefaultPrim().GetPath().AppendChild(TfToken("Materials"));
    auto surfaceOf = [&](const char* material) {
        return stage->GetPrimAtPath(
          materialsPath.AppendPath(SdfPath(std::string(material) + "/GltfPbr/GltfPbr")));
    };
    const UsdPrim blend = surfaceOf("Blend");
    const UsdPrim opaque = surfaceOf("Opaque");
    const UsdPrim plain = surfaceOf("Plain");
    ASSERT_TRUE(blend);
    ASSERT_TRUE(opaque);
    ASSERT_TRUE(plain);

    // Checks that input is a multiply of a constant by a geompropvalue reader of primvar.
    auto expectPrimvarMultiply = [&](const UsdPrim& surface,
                                     const char* input,
                                     const char* multiplyId,
                                     const char* readerId,
                                     const std::string& primvar,
                                     const VtValue& constant) {
        SCOPED_TRACE(input);
        const UsdPrim multiply = stage->GetPrimAtPath(connectedPrimPath(surface, input));
        ASSERT_TRUE(multiply);
        EXPECT_EQ(shaderId(multiply), TfToken(multiplyId));
        VtValue in1;
        EXPECT_TRUE(UsdShadeShader(multiply).GetInput(TfToken("in1")).Get(&in1));
        EXPECT_EQ(in1, constant);
        const UsdPrim reader = stage->GetPrimAtPath(connectedPrimPath(multiply, "in2"));
        ASSERT_TRUE(reader);
        EXPECT_EQ(shaderId(reader), TfToken(readerId));
        std::string geomprop;
        EXPECT_TRUE(UsdShadeShader(reader).GetInput(TfToken("geomprop")).Get(&geomprop));
        EXPECT_EQ(geomprop, primvar);
    };
    expectPrimvarMultiply(blend,
                          "base_color",
                          "ND_multiply_color3",
                          "ND_geompropvalue_color3",
                          "displayColor",
                          VtValue(GfVec3f(0.5f)));
    expectPrimvarMultiply(blend,
                          "alpha",
                          "ND_multiply_float",
                          "ND_geompropvalue_float",
                          "displayOpacity",
                          VtValue(0.75f));
    expectPrimvarMultiply(opaque,
                          "base_color",
                          "ND_multiply_color3",
                          "ND_geompropvalue_color3",
                          "displayColor",
                          VtValue(GfVec3f(1.0f)));
    EXPECT_TRUE(connectedPrimPath(opaque, "alpha").IsEmpty());
    EXPECT_TRUE(connectedPrimPath(plain, "base_color").IsEmpty());
    EXPECT_TRUE(connectedPrimPath(plain, "alpha").IsEmpty());
}

// An unlit material emits its base color over a black, non-reflective gltf_pbr surface.
TEST(GlTFSanityTests, ImportWritesGltfPbrUnlit)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeSpecGlossImages(tmp.path, 4, 4);
    const std::string material = R"({ "name": "Unlit", "extensions": { "KHR_materials_unlit": {} },
        "pbrMetallicRoughness": { "baseColorFactor": [ 0.2, 0.4, 0.6, 1 ],
                                  "roughnessFactor": 0.5 } })";
    const std::string path = writeSpecGlossMaterialsGltf(tmp.path, { material }).string();
    UsdStageRefPtr stage = openAssetStage(path, "writeGltfPbr=true");
    ASSERT_TRUE(stage);
    const UsdPrim surface = stage->GetPrimAtPath(
      stage->GetDefaultPrim().GetPath().AppendPath(SdfPath("Materials/Unlit/GltfPbr/GltfPbr")));
    ASSERT_TRUE(surface);
    const UsdShadeShader shader(surface);
    GfVec3f emissive(0.0f);
    GfVec3f baseColor(1.0f);
    float metallic = 1.0f;
    float specular = 1.0f;
    EXPECT_TRUE(shader.GetInput(TfToken("emissive")).Get(&emissive));
    EXPECT_TRUE(shader.GetInput(TfToken("base_color")).Get(&baseColor));
    EXPECT_TRUE(shader.GetInput(TfToken("metallic")).Get(&metallic));
    EXPECT_TRUE(shader.GetInput(TfToken("specular")).Get(&specular));
    EXPECT_TRUE(GfIsClose(emissive, GfVec3f(0.2f, 0.4f, 0.6f), 1e-6));
    EXPECT_EQ(baseColor, GfVec3f(0.0f));
    EXPECT_EQ(metallic, 0.0f);
    EXPECT_EQ(specular, 0.0f);
    EXPECT_FALSE(shader.GetInput(TfToken("roughness")));
}

// With writeGltfPbr, the default material of primitives without a material is a gltf_pbr network
// of an empty glTF material, multiplied by COLOR_0.
TEST(GlTFSanityTests, ImportWritesGltfPbrDefaultMaterial)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    const float data[] = { 0, 0, 0, 1,    0, 0, 0, 1,    0,               // POSITION
                           1, 0, 0, 0.5f, 0, 1, 0, 0.5f, 0, 0, 1, 0.5f }; // COLOR_0
    writeFile(tmp.path / "default_material.bin",
              std::string(reinterpret_cast<const char*>(data), sizeof(data)));
    writeFile(tmp.path / "default_material.gltf", R"({
        "asset": { "version": "2.0" },
        "buffers": [ { "uri": "default_material.bin", "byteLength": 84 } ],
        "bufferViews": [ { "buffer": 0, "byteLength": 36 },
                         { "buffer": 0, "byteOffset": 36, "byteLength": 48 } ],
        "accessors": [ { "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                         "min": [ 0, 0, 0 ], "max": [ 1, 1, 0 ] },
                       { "bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC4" } ],
        "materials": [ { "name": "Red",
                         "pbrMetallicRoughness": { "baseColorFactor": [ 1, 0, 0, 1 ] } } ],
        "meshes": [ { "primitives": [
            { "attributes": { "POSITION": 0 }, "material": 0 },
            { "attributes": { "POSITION": 0, "COLOR_0": 1 } } ] } ],
        "nodes": [ { "mesh": 0 } ],
        "scenes": [ { "nodes": [ 0 ] } ],
        "scene": 0
    })");
    UsdStageRefPtr stage =
      openAssetStage((tmp.path / "default_material.gltf").string(), "writeGltfPbr=true");
    ASSERT_TRUE(stage);

    UsdShadeMaterial defaultMaterial;
    for (const UsdPrim& prim : stage->Traverse()) {
        if (prim.IsA<UsdGeomMesh>()) {
            UsdShadeMaterial bound = UsdShadeMaterialBindingAPI(prim).ComputeBoundMaterial();
            if (bound && bound.GetPrim().GetName() != "Red") {
                defaultMaterial = bound;
            }
        }
    }
    ASSERT_TRUE(defaultMaterial);
    const UsdShadeShader surface = defaultMaterial.ComputeSurfaceSource({ TfToken("mtlx") });
    ASSERT_TRUE(surface);
    EXPECT_EQ(shaderId(surface.GetPrim()), TfToken("ND_gltf_pbr_surfaceshader"));

    float metallic = 0.0f;
    float roughness = 0.0f;
    EXPECT_TRUE(surface.GetInput(TfToken("metallic")).Get(&metallic));
    EXPECT_TRUE(surface.GetInput(TfToken("roughness")).Get(&roughness));
    EXPECT_EQ(metallic, 1.0f);
    EXPECT_EQ(roughness, 1.0f);
    EXPECT_TRUE(connectedPrimPath(surface.GetPrim(), "alpha").IsEmpty());

    // White times displayColor
    const UsdPrim multiply =
      stage->GetPrimAtPath(connectedPrimPath(surface.GetPrim(), "base_color"));
    ASSERT_TRUE(multiply);
    EXPECT_EQ(shaderId(multiply), TfToken("ND_multiply_color3"));
    GfVec3f in1(0.0f);
    EXPECT_TRUE(UsdShadeShader(multiply).GetInput(TfToken("in1")).Get(&in1));
    EXPECT_EQ(in1, GfVec3f(1.0f));
    const UsdPrim reader = stage->GetPrimAtPath(connectedPrimPath(multiply, "in2"));
    ASSERT_TRUE(reader);
    std::string geomprop;
    EXPECT_TRUE(UsdShadeShader(reader).GetInput(TfToken("geomprop")).Get(&geomprop));
    EXPECT_EQ(geomprop, "displayColor");
}

// Finite KHR values whose converted translation overflows a float are ignored rather than
// authored as infinite.
TEST(GlTFSanityTests, TextureTransformImportRejectsOverflow)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeSpecGlossImages(tmp.path, 4, 4);
    const std::string material =
      R"({ "name": "Transform", "pbrMetallicRoughness": { "baseColorTexture": { "index": 0,
             "extensions": { "KHR_texture_transform":
               { "offset": [ 0, 2e38 ], "scale": [ 1, 2e38 ] } } } } })";
    UsdStageRefPtr stage =
      openAssetStage(writeSpecGlossMaterialsGltf(tmp.path, { material }).string());
    ASSERT_TRUE(stage);
    UsdData imported;
    ASSERT_TRUE(readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), imported, "import"));
    const Input* input = findTexturedBaseColor(imported);
    ASSERT_TRUE(input);
    EXPECT_GE(input->image, 0);
    EXPECT_TRUE(input->hasDefaultTransform());
}

// The texCoord of KHR_texture_transform overrides the texCoord of the texture info.
TEST(GlTFSanityTests, TextureTransformTexCoordOverride)
{
    using namespace adobe::usd;
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeSpecGlossImages(tmp.path, 4, 4);
    const std::string material =
      R"({ "name": "Transform", "pbrMetallicRoughness": { "baseColorTexture": { "index": 0,
             "extensions": { "KHR_texture_transform": { "texCoord": 1 } } } } })";
    UsdStageRefPtr stage =
      openAssetStage(writeSpecGlossMaterialsGltf(tmp.path, { material }).string());
    ASSERT_TRUE(stage);
    UsdData imported;
    ASSERT_TRUE(readLayer(ReadLayerOptions{}, *stage->GetRootLayer(), imported, "import"));
    const Input* input = findTexturedBaseColor(imported);
    ASSERT_TRUE(input);
    EXPECT_EQ(input->uvIndex, 1);
}

// A finite UsdTransform2d whose glTF offset overflows a float is not exported.
TEST(GlTFSanityTests, TextureTransformExportRejectsOverflow)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeSolidPng(tmp.path / "texture.png", 2, 2, GfVec4f(0.5f, 0.5f, 0.5f, 1.0f));
    const std::filesystem::path usdPath = tmp.path / "overflow.usda";
    writeFile(usdPath, R"(#usda 1.0
def Xform "root"
{
    def Material "mat"
    {
        token outputs:surface.connect = </root/mat/surface.outputs:surface>
        def Shader "surface"
        {
            uniform token info:id = "UsdPreviewSurface"
            color3f inputs:diffuseColor.connect = </root/mat/tex.outputs:rgb>
            token outputs:surface
        }
        def Shader "reader"
        {
            uniform token info:id = "UsdPrimvarReader_float2"
            string inputs:varname = "st"
            float2 outputs:result
        }
        def Shader "xf"
        {
            uniform token info:id = "UsdTransform2d"
            float2 inputs:in.connect = </root/mat/reader.outputs:result>
            float2 inputs:scale = (1, 2e38)
            float2 inputs:translation = (0, 2e38)
            float2 outputs:result
        }
        def Shader "tex"
        {
            uniform token info:id = "UsdUVTexture"
            asset inputs:file = @texture.png@
            float2 inputs:st.connect = </root/mat/xf.outputs:result>
            float3 outputs:rgb
        }
    }
}
)");
    UsdStageRefPtr stage = UsdStage::Open(usdPath.string());
    ASSERT_TRUE(stage);
    const auto output = tmp.path / "exported.gltf";
    ASSERT_TRUE(stage->Export(output.string()));
    const auto gltf = parseExportedGltf(output.string());
    ASSERT_FALSE(gltf.is_null());
    const auto& texture =
      gltf.at("materials").at(0).at("pbrMetallicRoughness").at("baseColorTexture");
    EXPECT_FALSE(texture.contains("extensions") &&
                 texture.at("extensions").contains("KHR_texture_transform"));
}

// If the conversion fails without a diffuse texture, here because the specular-glossiness image
// can't be decoded, the diffuse factor still provides the base color and the opacity.
TEST(GlTFSanityTests, SpecGlossFailedConversionKeepsDiffuseFactor)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeSolidPng(tmp.path / "diffuse.png", 4, 4, GfVec4f(1.0f));
    writeFile(tmp.path / "specgloss.png", "not a png");
    UsdStageRefPtr stage =
      openAssetStage(writeSpecGlossMaterialGltf(tmp.path,
                                                R"("diffuseFactor": [ 0.2, 0.4, 0.6, 0.5 ],
                                    "specularGlossinessTexture": { "index": 1 })",
                                                R"("alphaMode": "BLEND",)")
                       .string());
    ASSERT_TRUE(stage);
    adobe::usd::Image image;
    EXPECT_FALSE(readStageTexture(stage, "specgloss-", image));

    UsdPrim shader = getOpenPbrSurfacePrim(stage, "/specgloss/Materials/SpecGloss");
    if (!shader) {
        GTEST_SKIP() << "OpenPBR surface shader not present (non-OpenPBR mode?)";
    }
    GfVec3f baseColor(0.0f);
    ASSERT_TRUE(getShaderInput(shader, "base_color", &baseColor)) << "base_color is missing";
    EXPECT_NEAR(baseColor[0], 0.2f, 1e-5f);
    EXPECT_NEAR(baseColor[1], 0.4f, 1e-5f);
    EXPECT_NEAR(baseColor[2], 0.6f, 1e-5f);
    float opacity = 1.0f;
    ASSERT_TRUE(getShaderInput(shader, "geometry_opacity", &opacity))
      << "geometry_opacity is missing";
    EXPECT_NEAR(opacity, 0.5f, 1e-5f);
}

// The alpha factors multiply the texture alphas: diffuseFactor's alpha scales the opacity of a
// diffuse texture with an alpha channel, and the glossinessFactor scales the glossiness of the
// specular-glossiness texture.
TEST(GlTFSanityTests, SpecGlossAlphaFactorsScaleTextureAlpha)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeSpecGlossImages(tmp.path, 8, 4);
    UsdStageRefPtr stage = openAssetStage(
      writeSpecGlossMaterialGltf(tmp.path,
                                 R"("diffuseFactor": [ 1, 1, 1, 0.5 ], "glossinessFactor": 0,
                                    "diffuseTexture": { "index": 0 },
                                    "specularGlossinessTexture": { "index": 1 })",
                                 R"("alphaMode": "BLEND",)")
        .string());
    ASSERT_TRUE(stage);

    adobe::usd::Image diffuse;
    ASSERT_TRUE(readStageTexture(stage, "specgloss-diffuse", diffuse));
    ASSERT_EQ(diffuse.channels, 4);
    EXPECT_NEAR(diffuse.pixels[3], 0.5f, 1.0f / 255.0f) << "diffuseFactor alpha was not applied";
    adobe::usd::Image metallicRoughness;
    ASSERT_TRUE(readStageTexture(stage, "specgloss-mr", metallicRoughness));
    EXPECT_NEAR(metallicRoughness.pixels[1], 1.0f, 1.0f / 255.0f)
      << "a zero glossinessFactor must make the material fully rough";

    UsdPrim shader = getOpenPbrSurfacePrim(stage, "/specgloss/Materials/SpecGloss");
    if (!shader) {
        GTEST_SKIP() << "OpenPBR surface shader not present (non-OpenPBR mode?)";
    }
    EXPECT_TRUE(UsdShadeShader(shader).GetInput(TfToken("geometry_opacity")).HasConnectedSource())
      << "the opacity must come from the converted diffuse texture";
}

// The converted textures keep the texture coordinate set and wrap modes of their sources.
TEST(GlTFSanityTests, SpecGlossKeepsTextureMapping)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeSpecGlossImages(tmp.path, 8, 4);
    UsdStageRefPtr stage =
      openAssetStage(writeSpecGlossMaterialsGltf(
                       tmp.path,
                       { specGlossMaterial("SpecGloss",
                                           R"("diffuseTexture": { "index": 0, "texCoord": 1 },
                               "specularGlossinessTexture": { "index": 1, "texCoord": 1 })") },
                       // The specular-glossiness texture clamps horizontally and mirrors vertically
                       R"("samplers": [ { "wrapS": 33071, "wrapT": 33648 } ],
           "textures": [ { "source": 0 }, { "source": 1, "sampler": 0 } ])")
                       .string());
    ASSERT_TRUE(stage);

    UsdShadeShader diffuseTexture = findStageTexture(stage, "specgloss-diffuse");
    UsdShadeShader mrTexture = findStageTexture(stage, "specgloss-mr");
    ASSERT_TRUE(diffuseTexture);
    ASSERT_TRUE(mrTexture);
    TfToken wrapS;
    TfToken wrapT;
    ASSERT_TRUE(mrTexture.GetInput(TfToken("wrapS")).Get(&wrapS));
    ASSERT_TRUE(mrTexture.GetInput(TfToken("wrapT")).Get(&wrapT));
    EXPECT_EQ(wrapS, TfToken("clamp"));
    EXPECT_EQ(wrapT, TfToken("mirror"));
    ASSERT_TRUE(diffuseTexture.GetInput(TfToken("wrapS")).Get(&wrapS));
    EXPECT_EQ(wrapS, TfToken("repeat"));

    // Only texture coordinate set 1 is read
    bool readsSet0 = false;
    bool readsSet1 = false;
    for (const UsdPrim& prim : stage->Traverse()) {
        readsSet0 |= prim.GetName() == TfToken("texCoordReader");
        readsSet1 |= prim.GetName() == TfToken("texCoordReader1");
    }
    EXPECT_TRUE(readsSet1) << "the converted textures must read texture coordinate set 1";
    EXPECT_FALSE(readsSet0) << "no texture reads texture coordinate set 0";
}

// When the specular-glossiness texture is dropped, the diffuse texture keeps the RGB diffuse
// factor.
TEST(GlTFSanityTests, SpecGlossDroppedSpecGlossKeepsDiffuseFactor)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeSpecGlossImages(tmp.path, 8, 4);
    UsdStageRefPtr stage =
      openAssetStage(writeSpecGlossMaterialGltf(tmp.path,
                                                R"("diffuseFactor": [ 0.2, 0.4, 0.6, 1 ],
                                    "diffuseTexture": { "index": 0 },
                                    "specularGlossinessTexture": { "index": 1, "texCoord": 1 })")
                       .string());
    ASSERT_TRUE(stage);
    EXPECT_FALSE(findStageTexture(stage, "specgloss-"));

    UsdShadeShader diffuseTexture = findStageTexture(stage, "diffuse");
    ASSERT_TRUE(diffuseTexture);
    GfVec4f scale(1.0f);
    ASSERT_TRUE(diffuseTexture.GetInput(TfToken("scale")).Get(&scale))
      << "the diffuse factor must scale the diffuse texture";
    EXPECT_NEAR(scale[0], 0.2f, 1e-5f);
    EXPECT_NEAR(scale[1], 0.4f, 1e-5f);
    EXPECT_NEAR(scale[2], 0.6f, 1e-5f);
}

// Materials sharing a conversion through the cache also share its transparency.
TEST(GlTFSanityTests, SpecGlossCachedConversionKeepsTransparency)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeSpecGlossImages(tmp.path, 8, 4, 0.5f);
    const std::string specGloss = R"("diffuseTexture": { "index": 0 },
                                     "specularGlossinessTexture": { "index": 1 })";
    UsdStageRefPtr stage = openAssetStage(
      writeSpecGlossMaterialsGltf(tmp.path,
                                  { specGlossMaterial("A", specGloss, R"("alphaMode": "BLEND",)"),
                                    specGlossMaterial("B", specGloss, R"("alphaMode": "BLEND",)") })
        .string());
    ASSERT_TRUE(stage);

    for (const char* material : { "A", "B" }) {
        SCOPED_TRACE(material);
        UsdPrim shader =
          getOpenPbrSurfacePrim(stage, std::string("/specgloss/Materials/") + material);
        if (!shader) {
            GTEST_SKIP() << "OpenPBR surface shader not present (non-OpenPBR mode?)";
        }
        EXPECT_TRUE(
          UsdShadeShader(shader).GetInput(TfToken("geometry_opacity")).HasConnectedSource())
          << "the opacity must come from the converted diffuse texture";
    }
}

// Materials sharing textures with different factors get different conversions, in either order.
TEST(GlTFSanityTests, SpecGlossCacheDistinguishesFactors)
{
    const std::string metallic = R"("diffuseTexture": { "index": 0 },
                                    "specularGlossinessTexture": { "index": 1 })";
    const std::string dielectric = R"("specularFactor": [ 0, 0, 0 ],
                                      "diffuseTexture": { "index": 0 },
                                      "specularGlossinessTexture": { "index": 1 })";
    for (bool metallicFirst : { true, false }) {
        SCOPED_TRACE(metallicFirst);
        ScopedTempDir tmp;
        ASSERT_FALSE(tmp.path.empty());
        writeSpecGlossImages(tmp.path, 8, 4);
        std::vector<std::string> materials = { specGlossMaterial("Metallic", metallic),
                                               specGlossMaterial("Dielectric", dielectric) };
        if (!metallicFirst) {
            std::swap(materials[0], materials[1]);
        }
        UsdStageRefPtr stage =
          openAssetStage(writeSpecGlossMaterialsGltf(tmp.path, materials).string());
        ASSERT_TRUE(stage);

        adobe::usd::Image metallicMr;
        adobe::usd::Image dielectricMr;
        ASSERT_TRUE(readStageTexture(
          stage, "specgloss-mr", metallicMr, SdfPath("/specgloss/Materials/Metallic")));
        ASSERT_TRUE(readStageTexture(
          stage, "specgloss-mr", dielectricMr, SdfPath("/specgloss/Materials/Dielectric")));
        EXPECT_GT(metallicMr.pixels[2], 0.1f) << "a bright specular color is metallic";
        EXPECT_NEAR(dielectricMr.pixels[2], 0.0f, 1.0f / 255.0f)
          << "a zero specularFactor is not metallic";
    }
}

// Materials sharing a diffuse texture, and a specular-glossiness image through samplers with
// different wrap modes, get their own conversions: textures of different sizes are resampled with
// their wrap modes, which affect the edge pixels of the converted textures.
TEST(GlTFSanityTests, SpecGlossConversionKeepsEachMaterialsWrapModes)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    writeSolidPng(tmp.path / "diffuse.png", 8, 8, GfVec4f(0.5f, 0.4f, 0.3f, 1.0f));
    {
        // A bright, metallic first column and dark, dielectric other columns, so that repeating the
        // image horizontally brings the bright column next to the last one
        adobe::usd::Image image;
        ASSERT_TRUE(image.allocate(4, 4, 4));
        for (int i = 0; i < 16; ++i) {
            const float value = i % 4 == 0 ? 0.9f : 0.1f;
            float* pixel = image.pixels.data() + i * 4;
            pixel[0] = pixel[1] = pixel[2] = value;
            pixel[3] = 0.5f;
        }
        adobe::usd::ImageAsset asset;
        asset.format = adobe::usd::ImageFormatPng;
        ASSERT_TRUE(image.write(asset));
        writeFile(tmp.path / "specgloss.png", std::string(asset.image.begin(), asset.image.end()));
    }
    // Texture 1 repeats and texture 2 clamps the same specular-glossiness image
    const std::string textures =
      R"("samplers": [ { "wrapS": 10497, "wrapT": 10497 }, { "wrapS": 33071, "wrapT": 33071 } ],
         "textures": [ { "source": 0 }, { "source": 1, "sampler": 0 },
                       { "source": 1, "sampler": 1 } ])";
    UsdStageRefPtr stage = openAssetStage(
      writeSpecGlossMaterialsGltf(
        tmp.path,
        { specGlossMaterial(
            "Repeat",
            R"("diffuseTexture": { "index": 0 }, "specularGlossinessTexture": { "index": 1 })"),
          specGlossMaterial(
            "Clamp",
            R"("diffuseTexture": { "index": 0 }, "specularGlossinessTexture": { "index": 2 })") },
        textures)
        .string());
    ASSERT_TRUE(stage);

    adobe::usd::Image repeat;
    adobe::usd::Image clamp;
    ASSERT_TRUE(
      readStageTexture(stage, "specgloss-diffuse", repeat, SdfPath("/specgloss/Materials/Repeat")));
    ASSERT_TRUE(
      readStageTexture(stage, "specgloss-diffuse", clamp, SdfPath("/specgloss/Materials/Clamp")));
    ASSERT_EQ(repeat.width, 8);
    ASSERT_EQ(clamp.width, 8);
    ASSERT_EQ(repeat.channels, clamp.channels);

    // Resampled to 8 pixels, the edge columns 0 and 7 reach past the image edges, and interior
    // columns like 3 don't
    auto columnDifference = [&](int x) {
        float difference = 0.0f;
        for (int y = 0; y < 8; ++y) {
            const size_t offset = (static_cast<size_t>(y) * 8 + x) * repeat.channels;
            for (int c = 0; c < 3; ++c) {
                difference = std::max(
                  difference, std::abs(repeat.pixels[offset + c] - clamp.pixels[offset + c]));
            }
        }
        return difference;
    };
    EXPECT_GT(columnDifference(0), 2.0f / 255.0f) << "the left edge must follow each wrap mode";
    EXPECT_GT(columnDifference(7), 2.0f / 255.0f) << "the right edge must follow each wrap mode";
    EXPECT_LT(columnDifference(3), 0.5f / 255.0f) << "interior pixels don't depend on wrap modes";
}

// Regression: a texture reader's fallback (a hot-pink "missing texture" color) must not be
// exported as a factor next to the texture, where viewers multiply it into the texels. Factors
// come from the texture scale when textured, and from the constant only when untextured.
TEST(GlTFSanityTests, ExportTexturedMaterialIgnoresReaderFallback)
{
    if (!adobe::usd::isNativeOpenPbrProcessingEnabled()) {
        GTEST_SKIP() << "Requires native OpenPBR processing";
    }

    UsdStageRefPtr stage = openAssetStage(assetDir + "TextureFallback.usda");
    ASSERT_TRUE(stage) << "Failed to open TextureFallback.usda";

    const std::string outPath = assetDir + "ExportTextureFallback_out.gltf";
    ASSERT_TRUE(stage->Export(outPath));

    const nlohmann::json gltf = parseExportedGltf(outPath);
    ASSERT_TRUE(gltf.is_object()) << "Exported GLTF is missing or not valid JSON: " << outPath;
    ASSERT_TRUE(gltf.contains("materials"));

    auto findMaterial = [&gltf](const std::string& name) -> nlohmann::json {
        for (const nlohmann::json& material : gltf["materials"]) {
            if (material.value("name", "") == name) {
                return material;
            }
        }
        return nullptr;
    };
    auto baseColorFactor = [](const nlohmann::json& material) -> std::vector<double> {
        const nlohmann::json& pbr = material["pbrMetallicRoughness"];
        if (pbr.contains("baseColorFactor")) {
            return pbr["baseColorFactor"].get<std::vector<double>>();
        }
        return { 1.0, 1.0, 1.0, 1.0 };
    };
    auto occlusionStrength = [](const nlohmann::json& material) -> double {
        return material["occlusionTexture"].value("strength", 1.0);
    };

    {
        const nlohmann::json material = findMaterial("FallbackDefaultScale");
        ASSERT_TRUE(material.is_object());
        ASSERT_TRUE(material["pbrMetallicRoughness"].contains("baseColorTexture"));
        ASSERT_TRUE(material.contains("occlusionTexture"));

        const std::vector<double> factor = baseColorFactor(material);
        ASSERT_EQ(factor.size(), 4u);
        for (size_t i = 0; i < 4; ++i) {
            EXPECT_DOUBLE_EQ(factor[i], 1.0) << "baseColorFactor[" << i << "]";
        }
        EXPECT_DOUBLE_EQ(occlusionStrength(material), 1.0);
    }
    {
        const nlohmann::json material = findMaterial("FallbackScaled");
        ASSERT_TRUE(material.is_object());
        ASSERT_TRUE(material["pbrMetallicRoughness"].contains("baseColorTexture"));
        ASSERT_TRUE(material.contains("occlusionTexture"));

        const std::vector<double> factor = baseColorFactor(material);
        ASSERT_EQ(factor.size(), 4u);
        EXPECT_NEAR(factor[0], 0.5, 1e-6);
        EXPECT_NEAR(factor[1], 0.25, 1e-6);
        EXPECT_NEAR(factor[2], 0.75, 1e-6);
        EXPECT_NEAR(factor[3], 0.5, 1e-6);
        EXPECT_NEAR(occlusionStrength(material), 0.6, 1e-6);
    }
    {
        const nlohmann::json material = findMaterial("ConstantFactors");
        ASSERT_TRUE(material.is_object());
        EXPECT_FALSE(material["pbrMetallicRoughness"].contains("baseColorTexture"));

        const std::vector<double> factor = baseColorFactor(material);
        ASSERT_EQ(factor.size(), 4u);
        EXPECT_NEAR(factor[0], 0.25, 1e-6);
        EXPECT_NEAR(factor[1], 0.5, 1e-6);
        EXPECT_NEAR(factor[2], 0.75, 1e-6);
        EXPECT_NEAR(factor[3], 0.5, 1e-6);
    }
}

// A texture whose image cannot be loaded is ignored, so the material keeps its factor.
TEST(GlTFSanityTests, MissingTextureKeepsFactor)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    UsdStageRefPtr stage = openAssetStage(
      writeSpecGlossMaterialsGltf(tmp.path, { R"({ "name": "Missing", "pbrMetallicRoughness": {
                                         "baseColorFactor": [ 0.2, 0.4, 0.6, 1 ],
                                         "baseColorTexture": { "index": 0 } } })" })
        .string());
    ASSERT_TRUE(stage);
    EXPECT_FALSE(findStageTexture(stage, "diffuse"));

    UsdPrim shader = getOpenPbrSurfacePrim(stage, "/specgloss/Materials/Missing");
    if (!shader) {
        GTEST_SKIP() << "OpenPBR surface shader not present (non-OpenPBR mode?)";
    }
    GfVec3f baseColor(0.0f);
    ASSERT_TRUE(getShaderInput(shader, "base_color", &baseColor)) << "base_color is missing";
    EXPECT_NEAR(baseColor[0], 0.2f, 1e-5f);
    EXPECT_NEAR(baseColor[1], 0.4f, 1e-5f);
    EXPECT_NEAR(baseColor[2], 0.6f, 1e-5f);
}

// The sampler of an animation channel. The values are x, y, z or x, y, z, w; for CUBICSPLINE, the
// in-tangent, the value and the out-tangent of each time.
struct GltfSampler
{
    int node;
    std::string path;
    std::vector<float> times;
    std::vector<GfVec4d> values;
    std::string interpolation = "LINEAR";
};

// The value of a channel at a time, by the rules of glTF
static GfVec4d
getGltfAnimatedValue(const GltfSampler& sampler, double time)
{
    const std::vector<float>& times = sampler.times;
    const std::vector<GfVec4d>& values = sampler.values;
    const bool isSpline = sampler.interpolation == "CUBICSPLINE";
    if (time <= times.front()) {
        return isSpline ? values[1] : values.front();
    }
    if (time >= times.back()) {
        return isSpline ? values[values.size() - 2] : values.back();
    }
    size_t k = 0;
    while (time >= times[k + 1]) {
        k++;
    }
    const double duration = times[k + 1] - times[k];
    const double t = (time - times[k]) / duration;
    if (sampler.interpolation == "STEP") {
        return values[k];
    }
    if (isSpline) {
        const GfVec4d v = values[3 * k + 1] * (2 * t * t * t - 3 * t * t + 1) +
                          values[3 * k + 2] * duration * (t * t * t - 2 * t * t + t) +
                          values[3 * k + 4] * (3 * t * t - 2 * t * t * t) +
                          values[3 * k + 3] * duration * (t * t * t - t * t);
        return sampler.path == "rotation" ? v.GetNormalized() : v;
    }
    const GfVec4d v0 = values[k];
    const GfVec4d v1 = values[k + 1];
    if (sampler.path == "rotation") {
        const double d = GfDot(v0, v1);
        const double a = std::acos(std::min(std::abs(d), 1.0));
        return v0 * (std::sin(a * (1 - t)) / std::sin(a)) +
               v1 * (std::copysign(std::sin(a * t), d) / std::sin(a));
    }
    return v0 * (1 - t) + v1 * t;
}

// Imports a skin with two joints, nodes 1 and 2, with the given animation, and expects the local
// transforms that the rules of glTF give, both for the joints and for the prims of their nodes.
static void
testAnimatedTransforms(const std::vector<GltfSampler>& samplers)
{
    ScopedTempDir tmp;
    ASSERT_FALSE(tmp.path.empty());
    nlohmann::json gltf = nlohmann::json::parse(R"({
        "asset": { "version": "2.0" },
        "scenes": [ { "nodes": [ 0 ] } ],
        "scene": 0,
        "nodes": [ { "name": "root", "children": [ 1, 3 ] },
                   { "name": "jointA", "children": [ 2 ], "translation": [ 1, 0, 0 ] },
                   { "name": "jointB", "translation": [ 0, 1, 0 ], "rotation": [ 0, 0.6, 0, 0.8 ] },
                   { "name": "skinned", "mesh": 0, "skin": 0 } ],
        "skins": [ { "joints": [ 1, 2 ] } ],
        "meshes": [ { "primitives": [
            { "attributes": { "POSITION": 0, "JOINTS_0": 1, "WEIGHTS_0": 2 } } ] } ],
        "animations": [ { "samplers": [], "channels": [] } ],
        "bufferViews": [],
        "accessors": []
    })");
    std::vector<float> data;
    auto addAccessor = [&](const std::vector<float>& values, const char* type, int size) {
        const size_t index = gltf["accessors"].size();
        gltf["bufferViews"].push_back({ { "buffer", 0 },
                                        { "byteOffset", data.size() * sizeof(float) },
                                        { "byteLength", values.size() * sizeof(float) } });
        gltf["accessors"].push_back({ { "bufferView", index },
                                      { "componentType", 5126 },
                                      { "count", values.size() / size },
                                      { "type", type } });
        data.insert(data.end(), values.begin(), values.end());
        return index;
    };
    addAccessor({ 0, 0, 0, 1, 0, 0, 0, 1, 0 }, "VEC3", 3);
    // All vertices follow the first joint: their indices are 0, also as unsigned bytes
    addAccessor({ 0, 0, 0 }, "SCALAR", 1);
    gltf["accessors"][1]["componentType"] = 5121;
    gltf["accessors"][1]["type"] = "VEC4";
    addAccessor({ 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0 }, "VEC4", 4);
    std::set<double> times = { -1, 5 };
    for (const GltfSampler& sampler : samplers) {
        const bool isRotation = sampler.path == "rotation";
        std::vector<float> values;
        for (const GfVec4d& value : sampler.values) {
            values.insert(values.end(), value.data(), value.data() + (isRotation ? 4 : 3));
        }
        nlohmann::json& animation = gltf["animations"][0];
        animation["channels"].push_back(
          { { "sampler", animation["samplers"].size() },
            { "target", { { "node", sampler.node }, { "path", sampler.path } } } });
        const size_t input = addAccessor(sampler.times, "SCALAR", 1);
        const size_t output = addAccessor(values, isRotation ? "VEC4" : "VEC3", isRotation ? 4 : 3);
        animation["samplers"].push_back(
          { { "input", input }, { "output", output }, { "interpolation", sampler.interpolation } });
        for (size_t k = 0; k < sampler.times.size(); k++) {
            times.insert(sampler.times[k]);
            if (k > 0) {
                times.insert(sampler.times[k - 1] * 0.7 + sampler.times[k] * 0.3);
            }
        }
    }
    gltf["buffers"] = { { { "uri", "animation.bin" },
                          { "byteLength", data.size() * sizeof(float) } } };
    writeFile(tmp.path / "animation.bin",
              std::string(reinterpret_cast<const char*>(data.data()), data.size() * sizeof(float)));
    writeFile(tmp.path / "animation.gltf", gltf.dump());
    UsdStageRefPtr stage = openAssetStage((tmp.path / "animation.gltf").string());
    ASSERT_TRUE(stage);

    UsdGeomXformable prims[2];
    UsdSkelSkeletonQuery skelQuery;
    UsdSkelCache cache;
    for (const UsdPrim& prim : stage->Traverse()) {
        if (prim.GetName() == "jointA" || prim.GetName() == "jointB") {
            prims[prim.GetName() == "jointB"] = UsdGeomXformable(prim);
        } else if (UsdSkelRoot skelRoot{ prim }) {
            cache.Populate(skelRoot, UsdPrimDefaultPredicate);
        } else if (UsdSkelSkeleton skeleton{ prim }) {
            skelQuery = cache.GetSkelQuery(skeleton);
        }
    }
    ASSERT_TRUE(prims[0] && prims[1] && skelQuery);

    // The scales of a UsdSkelAnimation are half floats
    const double tolerance = 1e-3;
    for (double time : times) {
        VtMatrix4dArray joints;
        ASSERT_TRUE(skelQuery.ComputeJointLocalTransforms(&joints, time));
        ASSERT_EQ(joints.size(), 2u);
        for (int i = 0; i < 2; i++) {
            const nlohmann::json& node = gltf["nodes"][i + 1];
            GfVec3d translation, scale(1);
            GfQuatd rotation(1);
            for (int j = 0; j < 3; j++) {
                translation[j] = node["translation"][j];
            }
            if (node.contains("rotation")) {
                const nlohmann::json& r = node["rotation"];
                rotation = GfQuatd(r[3], r[0], r[1], r[2]);
            }
            for (const GltfSampler& sampler : samplers) {
                if (sampler.node == i + 1) {
                    const GfVec4d v = getGltfAnimatedValue(sampler, time);
                    const GfVec3d xyz(v[0], v[1], v[2]);
                    if (sampler.path == "translation") {
                        translation = xyz;
                    } else if (sampler.path == "scale") {
                        scale = xyz;
                    } else {
                        rotation = GfQuatd(v[3], xyz);
                    }
                }
            }
            const GfMatrix4d expected =
              GfMatrix4d().SetScale(scale) * GfMatrix4d(GfRotation(rotation), translation);
            GfMatrix4d local;
            bool resetsXformStack;
            ASSERT_TRUE(prims[i].GetLocalTransformation(&local, &resetsXformStack, time));
            EXPECT_TRUE(GfIsClose(local, expected, tolerance))
              << "node " << i + 1 << " at " << time << ": " << local << ", expected " << expected;
            EXPECT_TRUE(GfIsClose(joints[i], expected, tolerance))
              << "joint " << i << " at " << time << ": " << joints[i] << ", expected " << expected;
        }
    }
}

// Two joints with different key times: each is also interpolated at the key times of the other. One
// key has the opposite sign, which is the same rotation.
TEST(GlTFSanityTests, JointsWithDifferentKeyTimes)
{
    testAnimatedTransforms(
      { { 1,
          "rotation",
          { 0, 1, 2 },
          { { 0, 0, 0, 1 }, { -0.96, 0, 0, -0.28 }, { 0, 0, 0.6, 0.8 } } },
        { 1, "translation", { 0, 1.5 }, { { 0, 0, 0, 0 }, { 0, 3, 0, 0 } } },
        { 2,
          "rotation",
          { 0, 0.4, 1.3, 2 },
          { { 0, 0.6, 0, 0.8 }, { 0, 0, 0, 1 }, { 0, 0.8, 0, 0.6 }, { 0, 0, 0, -1 } } },
        { 2, "scale", { 0.4, 2 }, { { 1, 1, 1, 0 }, { 2, 1, 4, 0 } } } });
}

// A channel with one key is constant
TEST(GlTFSanityTests, JointAnimationWithOneKey)
{
    testAnimatedTransforms({ { 1, "rotation", { 1 }, { { 0, 0, 0.6, 0.8 } } },
                             { 1, "translation", { 1 }, { { 0, 0, 3, 0 } } },
                             { 1, "scale", { 1 }, { { 2, 2, 2, 0 } } },
                             { 2, "rotation", { 0, 2 }, { { 0, 0, 0, 1 }, { 0, 0.8, 0, 0.6 } } } });
}

// STEP holds a value until the next key
TEST(GlTFSanityTests, StepAnimation)
{
    testAnimatedTransforms(
      { { 1,
          "rotation",
          { 0, 1, 2 },
          { { 0, 0, 0, 1 }, { 0, 0, 0.8, 0.6 }, { 0.6, 0, 0, 0.8 } },
          "STEP" },
        { 1, "translation", { 0.5, 1 }, { { 0, 0, 0, 0 }, { 0, 3, 0, 0 } }, "STEP" },
        { 2, "scale", { 0, 1.5 }, { { 1, 1, 1, 0 }, { 2, 1, 4, 0 } }, "STEP" },
        { 2, "rotation", { 0, 0.7, 2 }, { { 0, 0, 0, 1 }, { 0, 0.8, 0, 0.6 }, { 0, 0, 0, 1 } } } });
}

// CUBICSPLINE becomes samples of the curve, with normalized rotations
TEST(GlTFSanityTests, CubicSplineAnimation)
{
    testAnimatedTransforms(
      { { 1,
          "rotation",
          { 0, 1, 1.5 },
          { { 0, 0, 0, 0 },
            { 0, 0, 0, 1 },
            { 1, 0, 0, 0 },
            { 0, 1, 0, 0 },
            { 0, 0, 0.8, 0.6 },
            { 0, 0, -1, 0.5 },
            { 0, 0, 0, 0 },
            { 0.6, 0, 0, 0.8 },
            { 0, 0, 0, 0 } },
          "CUBICSPLINE" },
        { 1,
          "translation",
          { 0, 2 },
          { { 0, 0, 0, 0 },
            { 0, 0, 0, 0 },
            { 0, 4, 0, 0 },
            { 1, 0, 0, 0 },
            { 0, 3, 0, 0 },
            { 0, 0, 0, 0 } },
          "CUBICSPLINE" },
        { 2, "scale", { 0.5 }, { { 5, 5, 5, 0 }, { 1, 2, 3, 0 }, { 7, 7, 7, 0 } }, "CUBICSPLINE" },
        { 2,
          "translation",
          { 0, 0.7, 2 },
          { { 0, 0, 0, 0 }, { 0, 0.8, 0, 0 }, { 0, 0, 0, 0 } } } });
}
