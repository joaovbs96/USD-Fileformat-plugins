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
#include "objImport.h"
#include "debugCodes.h"
#include <fileformatutils/common.h>
#include <fileformatutils/featureFlags.h>
#include <fileformatutils/images.h>
#include <fileformatutils/materials.h>
#include <pxr/base/gf/math.h>
#include <pxr/pxr.h>
#include <pxr/usd/usdGeom/scope.h>
#include <pxr/usd/usdGeom/tokens.h>

#include <algorithm>
#include <cmath>
#include <string>

using namespace PXR_NS;

PXR_NAMESPACE_OPEN_SCOPE
// clang-format off
TF_DEFINE_PRIVATE_TOKENS(_groupOptionsTokens,
    (combineGroups)
    (separateGroupsAsSubsets)
    (separateGroupsAsMeshes)
);
// clang-format on
PXR_NAMESPACE_CLOSE_SCOPE

namespace adobe::usd {

void
SetExtent(VtVec3fArray vertexValues, UsdGeomMesh mesh)
{
    GfRange3f extent;
    for (const GfVec3f& pt : vertexValues) {
        extent.UnionWith(pt);
    }
    VtVec3fArray extentArray(2);
    extentArray[0] = extent.GetMin();
    extentArray[1] = extent.GetMax();
    mesh.GetExtentAttr().Set(extentArray);
}

const TfToken&
importChannel(ObjMapChannel channel)
{
    switch (channel) {
        case ObjMapChannelR:
            return AdobeTokens->r;
        case ObjMapChannelG:
            return AdobeTokens->g;
        case ObjMapChannelB:
            return AdobeTokens->b;
        // Note, these channels do not actually exists in the USD space and most modern image
        // formats. These are therefore somewhat arbitrary. The -imfchan option in an mtl file can
        // force the use of a specific single channel
        case ObjMapChannelM:
            return AdobeTokens->a;
        // Luminance is usually computed as a weighted average of RGB, which is not supported in
        // the current USD shading world. So we assume we're dealing with a gray scale texture and
        // just use the first channel.
        case ObjMapChannelL:
            return AdobeTokens->r;
        case ObjMapChannelZ:
            return AdobeTokens->a;
    }

    return AdobeTokens->r;
}

// Exporters often write Ni 1 (or 0) for an index of refraction that was never set. An index of 1 or
// less does not refract, so treat it as unset and keep the default.
float
unsetIfNoRefraction(float ni)
{
    return ni > 1.0001f ? ni : -1.0f;
}

GfVec4f
makeVec4f(float value)
{
    return GfVec4f(value);
}

GfVec4f
makeVec4f(const GfVec3f value)
{
    return GfVec4f(value[0], value[1], value[2], 1);
}

template<typename T>
bool
importMaterialProperty(const ObjMap& map,
                       Input& input,
                       const TfToken& channel,
                       const T& value,
                       const T& defaultValue = T(0.0f))
{
    if (map.defined) {
        // Suppress the texture only on an explicit zero that differs from the channel default: the
        // result is then known to be zero (e.g. glow 0 with default -1, or d 0 with default 1).
        // A zero that equals the default is a placeholder, not an explicit suppression - most
        // notably Kd 0 0 0, which Maya writes when a texture is connected to the color. In that
        // case the map is the authoritative source and must be kept, otherwise the surface renders
        // as flat black instead of the texture.
        if (value == T(0.0f) && value != defaultValue) {
            input.value = value;
            return true;
        }
        input.image = map.image;
        input.uvIndex = 0;
        input.channel = channel;
        input.wrapS = map.clamp ? AdobeTokens->clamp : AdobeTokens->repeat;
        input.wrapT = input.wrapS;
        // A single channel is data, which the auto color space would decode as sRGB
        if (channel != AdobeTokens->rgb) {
            input.colorspace = AdobeTokens->raw;
        }
        if (value != T(-1) && value != defaultValue) { // different than the default value
            input.scale = makeVec4f(value);
        }
        if (map.origin != GfVec3f(0.0f)) {
            input.uvTranslation = GfVec2f(map.origin[0], map.origin[1]);
        }
        if (map.scale != GfVec3f(1.0f)) {
            input.uvScale = GfVec2f(map.scale[0], map.scale[1]);
        }
        return true;
    } else if (value != T(-1)) { // different than the default value
        // Only emit a value if it differs from the default
        if (value != defaultValue) {
            input.value = value;
        }
        return true;
    }
    return false;
}

// Imports Kd, Ks, Ns or Pr and its map. A zero without a map is a value of its own here, so unlike
// other zeros it is kept: neither the surface shaders nor the Phong conversion default to zero.
template<typename T>
bool
importMaterialPropertyWithZero(const ObjMap& map,
                               Input& input,
                               const TfToken& channel,
                               const T& value)
{
    bool imported = importMaterialProperty(map, input, channel, value);
    if (!map.defined && value == T(0.0f)) {
        input.value = value;
    }
    return imported;
}

// The specification multiplies map_Ns by Ns, so the map holds the exponent itself without one
constexpr float kDefaultShininess = 1.0f;

// Derives a PBR roughness value from a Phong/Blinn specular color and shininess exponent, without
// the metallic solve. Plain OBJ (.mtl) materials carry no reflectivity or metalness channel, so
// they should stay dielectric (metalness 0); running the full phong-to-PBR metallic solve on them
// over-metallics painted surfaces whose bright specular reads as metal. Authoring roughness here
// also stops it from falling back to the schema default, which renders the surface too glossy or
// too matte depending on the target material model.
//
// NOTE: this duplicates the equivalent shininess-to-roughness conversion in the FBX importer.
// The two should be consolidated into a single shared helper once both import paths stabilize.
void
shininessToRoughness(InputTranslator& inputTranslator,
                     const Input& specular,
                     const Input& shininess,
                     Input& roughness)
{
    // Texture-backed specular/shininess: bake through the shared phong conversion and keep only
    // the roughness output (the diffuse and metallic results are discarded).
    if (specular.image >= 0 || shininess.image >= 0) {
        Input unusedDiffuse;
        Input unusedMetallic;
        inputTranslator.translatePhong2PBR(Input(),
                                           specular,
                                           shininess,
                                           unusedDiffuse,
                                           unusedMetallic,
                                           roughness,
                                           kDefaultShininess);
        return;
    }

    // Value-based path: compute roughness directly, mirroring the roughness half of phongToPbr()
    // without the metallic solve. alpha = sqrt(2 / (shininess * specularIntensity + 2)); very high
    // shininess maps below the mirror threshold and is clamped to a perfect mirror (roughness 0).
    constexpr float mirrorThreshold = 0.08f;
    GfVec3f ks = (!specular.value.IsEmpty() && specular.value.IsHolding<GfVec3f>())
                   ? specular.value.UncheckedGet<GfVec3f>()
                   : GfVec3f(0.5f);
    float ns = shininess.value.IsHolding<float>() ? shininess.value.UncheckedGet<float>() : 0.5f;
    float specularIntensity = 0.2125f * ks[0] + 0.7154f * ks[1] + 0.0721f * ks[2];
    float value = std::sqrt(2.0f / (std::max(0.0f, ns * specularIntensity) + 2.0f));
    if (value < mirrorThreshold) {
        value = 0.0f;
    }
    roughness.value = value;
}

void
importEmissive(const ObjMaterial& m,
               InputTranslator& inputTranslator,
               const Input& diffuse,
               Input& emissiveColor)
{
    // Emissive is a bit more complicated, since we have to potentially combine two sources
    // of information:
    // * Ke is material emission and is a color value
    // * glow is a multiplier float value (Adobe extension)
    // If both are present they should be multiplied together, but if only glow is present we
    // multiply it by the base color
    Input Ke;
    importMaterialProperty(m.mapKe, Ke, AdobeTokens->rgb, m.ke);
    Input glow;
    importMaterialProperty(m.mapGlow, glow, AdobeTokens->r, m.glow, -1.0f);
    if (!glow.isEmpty()) {
        if (!glow.isZeroInput()) {
            if (!Ke.isEmpty()) {
                TF_DEBUG_MSG(FILE_FORMAT_OBJ, "  Multiply Ke with glow\n");
                inputTranslator.translateFactor(Ke, glow, emissiveColor);
            } else {
                TF_DEBUG_MSG(FILE_FORMAT_OBJ, "  Multiply diffuse with glow\n");
                inputTranslator.translateFactor(diffuse, glow, emissiveColor);
            }
        } else {
            // If glow is zero we get zero emission
        }
    } else {
        inputTranslator.translateDirect(Ke, emissiveColor);
    }
}

// Scales the slope of a normal map by -bm, as glTF does with the scale of a normal texture.
// Returns the scale.
float
importNormalScale(const ObjMap& norm, Input& normal)
{
    const float scale = norm.defined ? norm.bumpMultiplier : 1.0f;
    if (scale != 1.0f) {
        normal.scale = GfVec4f(2.0f * scale, 2.0f * scale, 2.0f, 1.0f);
        normal.bias = GfVec4f(-scale, -scale, -1.0f, 0.0f);
    }
    return scale;
}

// The illumination models 4, 6, 7 and 9 describe glass. Models 6 and 7 refract: the surface is
// fully transmissive and the dissolve still cuts it out. Models 4 and 9 use the dissolve as the
// transparency of the glass, so it becomes the transmission (1 - d) instead of an opacity. Tf is
// the color of the transmitted light.
void
importIllumGlass(const ObjMaterial& m,
                 Input& opacity,
                 Input& transmission,
                 Input& transmissionColor)
{
    if (m.illum == 6 || m.illum == 7) {
        transmission.value = 1.0f;
    } else if (m.illum == 4 || m.illum == 9) {
        if (opacity.image >= 0) {
            transmission = opacity;
            transmission.scale = -transmission.scale;
            transmission.bias = GfVec4f(1.0f);
        } else if (opacity.value.IsHolding<float>()) {
            transmission.value = 1.0f - GfClamp(opacity.value.UncheckedGet<float>(), 0.0f, 1.0f);
        }
        opacity = Input();
    } else {
        return;
    }
    if (m.tf[0] >= 0.0f && m.tf != GfVec3f(0.0f)) {
        transmissionColor.value = m.tf;
    }
}

// A map_d is read through its alpha channel when the image has one, unless -imfchan names a
// channel. Exporters store cutout opacity in the alpha of the color texture, whose other channels
// carry color.
const TfToken&
importMapDChannel(const ObjMap& map)
{
    if (!map.channelSet && map.imageChannels == 4) {
        return AdobeTokens->a;
    }
    return importChannel(map.channel);
}

// Imports the disp map: a height along the normal in scene units, which -mm maps to
// base + gain * texel.
void
importDisplacement(const ObjMaterial& m, InputTranslator& inputTranslator, Input& displacement)
{
    Input disp;
    if (importMaterialProperty(m.disp, disp, importChannel(m.disp.channel), -1)) {
        disp.scale = GfVec4f(m.disp.gain);
        disp.bias = GfVec4f(m.disp.base);
        inputTranslator.translateDirect(disp, displacement);
    }
}

bool
importObj(const ImportObjOptions& options, Obj& obj, UsdData& usd)
{
    // The obj importer collects filenames in the Obj object- add these files to UsdData so that it
    // will be incorporated in the metadata
    for (const std::string& filename : obj.importedFilenames) {
        usd.importedFileNames.insert(filename);
    }

    usd.metadata.SetValueAtPath("hasAdobeProperties", VtValue(obj.hasAdobeProperties));
    if (!obj.originalColorSpace.IsEmpty()) {
        usd.metadata.SetValueAtPath(AdobeTokens->originalColorSpace,
                                    VtValue(obj.originalColorSpace));
    }
    if (options.importMaterials) {
        InputTranslator inputTranslator(options.importImages, obj.images, DEBUG_TAG);
        inputTranslator.setDeferImages(options.importImages && options.deferImages);
        if (isNativeOpenPbrProcessingEnabled()) {

            usd.openPbrMaterials.resize(obj.materials.size());
            for (size_t i = 0; i < obj.materials.size(); i++) {
                const ObjMaterial& m = obj.materials[i];
                OpenPbrMaterial& um = usd.openPbrMaterials[i];
                TF_DEBUG_MSG(FILE_FORMAT_OBJ, "Import material: %s\n", m.name.c_str());
                um.name = m.name;
                Input diffuse;
                Input roughness;
                Input metallic;
                Input specular;
                Input glosiness;
                Input normal;
                Input bump;
                Input opacity;
                Input ior;
                Input sheen;
                Input clearcoat;
                Input clearcoatRoughness;
                Input anisotropy;
                Input transmission;
                Input absorptionColor;
                importMaterialPropertyWithZero(m.mapKd, diffuse, AdobeTokens->rgb, m.kd);
                bool hasRoughness = importMaterialPropertyWithZero(
                  m.mapRoughness, roughness, AdobeTokens->r, m.roughness);
                bool hasMetallic =
                  importMaterialProperty(m.mapMetallic, metallic, AdobeTokens->r, m.metallic);
                if (hasRoughness || hasMetallic) {
                    inputTranslator.translateDirect(diffuse, um.base_color);
                    inputTranslator.translateDirect(metallic, um.base_metalness);
                    inputTranslator.translateDirect(roughness, um.specular_roughness);
                } else {
                    importMaterialPropertyWithZero(m.mapKs, specular, AdobeTokens->rgb, m.ks);
                    specular.colorspace = AdobeTokens->sRGB;
                    importMaterialPropertyWithZero(
                      m.mapNs, glosiness, importChannel(m.mapNs.channel), m.ns);
                    if (options.importPhong) {
                        inputTranslator.translatePhong2PBR(diffuse,
                                                           specular,
                                                           glosiness,
                                                           um.base_color,
                                                           um.base_metalness,
                                                           um.specular_roughness,
                                                           kDefaultShininess);
                    } else {
                        // Derive roughness from the shininess so glossiness isn't lost to the
                        // schema default. Metalness is left at its default (0): plain OBJ
                        // materials have no metalness channel, so skipping the full phong-to-PBR
                        // metallic solve keeps them dielectric instead of over-metallicking
                        // painted surfaces whose bright specular would read as metal.
                        inputTranslator.translateDirect(diffuse, um.base_color);
                        shininessToRoughness(
                          inputTranslator, specular, glosiness, um.specular_roughness);
                    }
                    // The illumination models 0 and 1 have no highlights
                    if (m.illum == 0 || m.illum == 1) {
                        um.specular_weight = Input{ VtValue(0.0f) };
                    }
                }
                importMaterialProperty(m.norm, normal, AdobeTokens->rgb, GfVec3f(-1));
                importMaterialProperty(m.bump, bump, importChannel(m.bump.channel), -1);
                importMaterialProperty(ObjMap(), ior, TfToken(), unsetIfNoRefraction(m.ni), 1.5f);
                importMaterialProperty(ObjMap(), sheen, TfToken(), m.sheen);
                importMaterialProperty(ObjMap(), clearcoat, TfToken(), m.clearcoat);
                importMaterialProperty(
                  ObjMap(), clearcoatRoughness, TfToken(), m.clearcoatRoughness);
                importMaterialProperty(ObjMap(), anisotropy, TfToken(), m.anisotropy);

                importEmissive(m, inputTranslator, diffuse, um.emission_color);
                // Ke is the emitted color itself, so it is not scaled
                if (!um.emission_color.isEmpty()) {
                    um.emission_luminance = Input{ VtValue(1.0f) };
                    um.emissionLuminanceIsUnscaled = true;
                }

                // mapOpacity is a mdl driven map and is a gray scale texture, it can always be read
                // via the red channel. d multiplies either map, so it does not replace map_d.
                if (m.mapOpacity.defined) {
                    importMaterialProperty(m.mapOpacity, opacity, AdobeTokens->r, m.d, 1.0f);
                } else {
                    importMaterialProperty(m.mapD, opacity, importMapDChannel(m.mapD), m.d, 1.0f);
                }

                bool hasTranslucence = importMaterialProperty(
                  m.mapTranslucence, transmission, AdobeTokens->r, m.translucence);
                Input transmissionColor;
                if (!hasTranslucence) {
                    importIllumGlass(m, opacity, transmission, transmissionColor);
                }

                // The slope of a bump map is its height difference per texel times -bm
                inputTranslator.translateNormals(
                  bump, normal, um.geometry_normal, m.bump.bumpMultiplier);
                um.normalScale = importNormalScale(m.norm, um.geometry_normal);
                importDisplacement(m, inputTranslator, um.displacement);
                inputTranslator.translateDirect(opacity, um.geometry_opacity);
                inputTranslator.translateDirect(ior, um.specular_ior);
                inputTranslator.translateDirect(sheen, um.fuzz_weight);
                inputTranslator.translateDirect(clearcoat, um.coat_weight);
                inputTranslator.translateDirect(clearcoatRoughness, um.coat_roughness);
                inputTranslator.translateDirect(anisotropy, um.specular_roughness_anisotropy);

                if (hasTranslucence) {
                    inputTranslator.translateDirect(transmission, um.transmission_weight);
                    // Setup tinting of the translucent parts by the diffuse/base color
                    um.transmission_color = um.base_color;
                } else {
                    inputTranslator.translateDirect(transmission, um.transmission_weight);
                    inputTranslator.translateDirect(transmissionColor, um.transmission_color);
                }
            }
        } else {

            usd.materials.resize(obj.materials.size());
            for (size_t i = 0; i < obj.materials.size(); i++) {
                const ObjMaterial& m = obj.materials[i];
                Material& um = usd.materials[i];
                TF_DEBUG_MSG(FILE_FORMAT_OBJ, "Import material: %s\n", m.name.c_str());
                um.name = m.name;
                Input diffuse;
                Input roughness;
                Input metallic;
                Input specular;
                Input glosiness;
                Input normal;
                Input bump;
                Input opacity;
                Input ior;
                Input clearcoat;
                Input clearcoatRoughness;
                Input anisotropy;
                Input transmission;
                Input absorptionColor;
                importMaterialPropertyWithZero(m.mapKd, diffuse, AdobeTokens->rgb, m.kd);
                bool hasRoughness = importMaterialPropertyWithZero(
                  m.mapRoughness, roughness, AdobeTokens->r, m.roughness);
                bool hasMetallic =
                  importMaterialProperty(m.mapMetallic, metallic, AdobeTokens->r, m.metallic);
                if (hasRoughness || hasMetallic) {
                    inputTranslator.translateDirect(diffuse, um.diffuseColor);
                    inputTranslator.translateDirect(metallic, um.metallic);
                    inputTranslator.translateDirect(roughness, um.roughness);
                } else {
                    importMaterialPropertyWithZero(m.mapKs, specular, AdobeTokens->rgb, m.ks);
                    specular.colorspace = AdobeTokens->sRGB;
                    importMaterialPropertyWithZero(
                      m.mapNs, glosiness, importChannel(m.mapNs.channel), m.ns);
                    if (options.importPhong) {
                        inputTranslator.translatePhong2PBR(diffuse,
                                                           specular,
                                                           glosiness,
                                                           um.diffuseColor,
                                                           um.metallic,
                                                           um.roughness,
                                                           kDefaultShininess);
                    } else {
                        // Derive roughness from the shininess so glossiness isn't lost to the
                        // schema default. Metalness is left at its default (0): plain OBJ
                        // materials have no metalness channel, so skipping the full phong-to-PBR
                        // metallic solve keeps them dielectric instead of over-metallicking
                        // painted surfaces whose bright specular would read as metal.
                        inputTranslator.translateDirect(diffuse, um.diffuseColor);
                        shininessToRoughness(inputTranslator, specular, glosiness, um.roughness);
                    }
                    // The illumination models 0 and 1 have no highlights
                    if (m.illum == 0 || m.illum == 1) {
                        um.specularLevel = Input{ VtValue(0.0f) };
                    }
                }
                importMaterialProperty(m.norm, normal, AdobeTokens->rgb, GfVec3f(-1));
                importMaterialProperty(m.bump, bump, importChannel(m.bump.channel), -1);
                importMaterialProperty(ObjMap(), ior, TfToken(), unsetIfNoRefraction(m.ni), 1.5f);
                importMaterialProperty(ObjMap(), clearcoat, TfToken(), m.clearcoat);
                importMaterialProperty(
                  ObjMap(), clearcoatRoughness, TfToken(), m.clearcoatRoughness);
                importMaterialProperty(ObjMap(), anisotropy, TfToken(), m.anisotropy);

                importEmissive(m, inputTranslator, diffuse, um.emissiveColor);

                // mapOpacity is a mdl driven map and is a gray scale texture, it can always be read
                // via the red channel. d multiplies either map, so it does not replace map_d.
                if (m.mapOpacity.defined) {
                    importMaterialProperty(m.mapOpacity, opacity, AdobeTokens->r, m.d, 1.0f);
                } else {
                    importMaterialProperty(m.mapD, opacity, importMapDChannel(m.mapD), m.d, 1.0f);
                }

                bool hasTranslucence = importMaterialProperty(
                  m.mapTranslucence, transmission, AdobeTokens->r, m.translucence);
                Input transmissionColor;
                if (!hasTranslucence) {
                    importIllumGlass(m, opacity, transmission, transmissionColor);
                }

                // The slope of a bump map is its height difference per texel times -bm
                inputTranslator.translateNormals(bump, normal, um.normal, m.bump.bumpMultiplier);
                if (float scale = importNormalScale(m.norm, um.normal); scale != 1.0f) {
                    um.normalScale.value = scale;
                }
                importDisplacement(m, inputTranslator, um.displacement);
                inputTranslator.translateDirect(opacity, um.opacity);
                inputTranslator.translateDirect(ior, um.ior);
                inputTranslator.translateDirect(clearcoat, um.clearcoat);
                inputTranslator.translateDirect(clearcoatRoughness, um.clearcoatRoughness);
                inputTranslator.translateDirect(anisotropy, um.anisotropyLevel);

                if (hasTranslucence) {
                    inputTranslator.translateDirect(transmission, um.transmission);
                    // Setup tinting of the translucent parts by the diffuse/base color
                    um.absorptionColor = um.diffuseColor;
                } else {
                    inputTranslator.translateDirect(transmission, um.transmission);
                    inputTranslator.translateDirect(transmissionColor, um.absorptionColor);
                }
            }
        }
        usd.images = std::move(inputTranslator.getImages());
    }
    if (options.importGeometry) {
        int current_material = -1;
        bool convertToLinear = (obj.originalColorSpace == AdobeTokens->sRGB);

        // Determine group handling mode
        // Default is "separateGroupsAsMeshes" if empty or unspecified (backwards compatible)
        bool useCombineGroups = options.groupOptions == _groupOptionsTokens->combineGroups;
        bool useSeparateGroupsAsSubsets =
          options.groupOptions == _groupOptionsTokens->separateGroupsAsSubsets;
        bool useSeparateGroupsAsMeshes =
          options.groupOptions.IsEmpty() ||
          options.groupOptions == _groupOptionsTokens->separateGroupsAsMeshes;

        // Warn if an unrecognized groupOptions value was provided and default to
        // separateGroupsAsMeshes
        if (!options.groupOptions.IsEmpty() && !useCombineGroups && !useSeparateGroupsAsSubsets &&
            !useSeparateGroupsAsMeshes) {
            TF_WARN("Unrecognized groupOptions value '%s'. Expected 'combineGroups', "
                    "'separateGroupsAsSubsets', or 'separateGroupsAsMeshes'. Defaulting to "
                    "'separateGroupsAsMeshes'.",
                    options.groupOptions.GetText());
            useSeparateGroupsAsMeshes = true;
        }

        for (const ObjObject& o : obj.objects) {
            auto [nodeIndex, node] = usd.addNode(-1);
            node.name = o.name;

            if (useCombineGroups || useSeparateGroupsAsSubsets) {
                // Combine all groups into a single mesh
                // With separateSubgroups, also create GeomSubsets for each group
                // First, count total sizes to pre-allocate
                size_t totalVertices = 0;
                size_t totalFaces = 0;
                size_t totalIndices = 0;
                size_t totalUvs = 0;
                size_t totalUvIndices = 0;
                size_t totalNormals = 0;
                size_t totalNormalIndices = 0;
                size_t totalColors = 0;
                // Track if any group has these attributes (groups without them get placeholder
                // values)
                bool hasUvs = false;
                bool hasNormals = false;
                bool hasColors = false;

                for (const ObjGroup& g : o.groups) {
                    if (g.faces.empty())
                        continue;
                    totalVertices += g.vertices.size();
                    totalFaces += g.faces.size();
                    totalIndices += g.indices.size();
                    if (g.uvs.size()) {
                        hasUvs = true;
                        totalUvs += g.uvs.size();
                        totalUvIndices += g.uvIndices.size();
                    }
                    if (g.normals.size()) {
                        hasNormals = true;
                        totalNormals += g.normals.size();
                        totalNormalIndices += g.normalIndices.size();
                    }
                    if (g.colors.size()) {
                        hasColors = true;
                        totalColors += g.colors.size();
                    }
                }

                // Skip if no geometry
                if (totalFaces == 0) {
                    TF_DEBUG_MSG(FILE_FORMAT_OBJ,
                                 "Skipping object %s - no faces after combining groups\n",
                                 o.name.c_str());
                    continue;
                }

                auto [meshIndex, mesh] = usd.addMesh();
                node.staticMeshes.push_back(meshIndex);

                // Leave name empty - uniquifyNames() will set it to "Mesh" as the default, since
                // all meshes are combined into a single mesh
                mesh.doubleSided = true;

                // Pre-allocate
                mesh.points.reserve(totalVertices);
                mesh.faces.reserve(totalFaces);
                mesh.indices.reserve(totalIndices);
                if (hasUvs) {
                    // Reserve +1 for placeholder UV at index 0 (used by groups without UVs)
                    mesh.uvs.values.reserve(totalUvs + 1);
                    mesh.uvs.indices.reserve(totalUvIndices);
                    // Add placeholder UV at index 0 for groups that don't have UVs
                    mesh.uvs.values.push_back(GfVec2f(0.0f, 0.0f));
                }
                if (hasNormals) {
                    // Reserve +1 for placeholder normal at index 0 (used by groups without normals)
                    mesh.normals.values.reserve(totalNormals + 1);
                    mesh.normals.indices.reserve(totalNormalIndices);
                    // Add placeholder normal at index 0 for groups that don't have normals
                    mesh.normals.values.push_back(GfVec3f(0.0f, 1.0f, 0.0f));
                }

                VtVec3fArray combinedColors;
                if (hasColors) {
                    combinedColors.reserve(totalColors);
                }

                // Track offsets for index remapping
                int vertexOffset = 0;
                int uvOffset = hasUvs ? 1 : 0; // Start at 1 if we added a placeholder UV
                int normalOffset =
                  hasNormals ? 1 : 0; // Start at 1 if we added a placeholder normal
                int faceOffset = 0;

                // Faces of the combined mesh per material, in order of first use. Used to create
                // one GeomSubset per material.
                struct MaterialFaces
                {
                    int material;
                    VtIntArray faces;
                };
                std::vector<MaterialFaces> materialFaces;
                auto addMaterialFace = [&](int material, int face) {
                    for (MaterialFaces& mf : materialFaces) {
                        if (mf.material == material) {
                            mf.faces.push_back(face);
                            return;
                        }
                    }
                    materialFaces.push_back({ material, VtIntArray() });
                    materialFaces.back().faces.push_back(face);
                };

                // Combine all groups
                for (const ObjGroup& g : o.groups) {
                    if (g.faces.empty())
                        continue;

                    // Collect the faces of each material used by the group
                    if (g.subsets.empty()) {
                        for (size_t i = 0; i < g.faces.size(); i++) {
                            addMaterialFace(g.material, faceOffset + static_cast<int>(i));
                        }
                    }
                    for (const ObjSubset& s : g.subsets) {
                        for (int face : s.faces) {
                            addMaterialFace(s.material, faceOffset + face);
                        }
                        if (s.material >= 0) {
                            current_material = s.material;
                        }
                    }

                    // Append vertices (using push_back for USD version compatibility)
                    for (const auto& v : g.vertices) {
                        mesh.points.push_back(v);
                    }

                    // Append faces
                    for (const auto& f : g.faces) {
                        mesh.faces.push_back(f);
                    }

                    // Append indices with offset
                    for (int idx : g.indices) {
                        mesh.indices.push_back(idx + vertexOffset);
                    }

                    // Append UVs if present
                    if (hasUvs) {
                        if (g.uvs.size()) {
                            for (const auto& uv : g.uvs) {
                                mesh.uvs.values.push_back(uv);
                            }
                            for (int idx : g.uvIndices) {
                                mesh.uvs.indices.push_back(idx + uvOffset);
                            }
                            uvOffset += g.uvs.size();
                        } else {
                            // Group has no UVs but others do - add placeholder indices
                            for (size_t i = 0; i < g.indices.size(); i++) {
                                mesh.uvs.indices.push_back(0);
                            }
                        }
                    }

                    // Append normals if present
                    if (hasNormals) {
                        if (g.normals.size()) {
                            for (const auto& n : g.normals) {
                                mesh.normals.values.push_back(n);
                            }
                            for (int idx : g.normalIndices) {
                                mesh.normals.indices.push_back(idx + normalOffset);
                            }
                            normalOffset += g.normals.size();
                        } else {
                            // Group has no normals but others do - add placeholder indices
                            for (size_t i = 0; i < g.indices.size(); i++) {
                                mesh.normals.indices.push_back(0);
                            }
                        }
                    }

                    // Append colors if present
                    if (hasColors) {
                        if (g.colors.size()) {
                            if (convertToLinear) {
                                for (const auto& c : g.colors) {
                                    combinedColors.push_back(GfVec3f(
                                      srgbToLinear(c[0]), srgbToLinear(c[1]), srgbToLinear(c[2])));
                                }
                            } else {
                                for (const auto& c : g.colors) {
                                    combinedColors.push_back(c);
                                }
                            }
                        } else {
                            // Group has no colors but others do - add default white
                            for (size_t i = 0; i < g.vertices.size(); i++) {
                                combinedColors.push_back(GfVec3f(1.0f, 1.0f, 1.0f));
                            }
                        }
                    }

                    vertexOffset += g.vertices.size();
                    faceOffset += g.faces.size();
                }

                // Set interpolation modes
                if (hasUvs) {
                    mesh.uvs.interpolation = UsdGeomTokens->faceVarying;
                }
                if (hasNormals) {
                    mesh.normals.interpolation = UsdGeomTokens->faceVarying;
                }
                if (hasColors) {
                    auto [colorSetIndex, color] = usd.addColorSet(meshIndex);
                    color.values = std::move(combinedColors);
                    color.interpolation = UsdGeomTokens->vertex;
                }

                // Create one GeomSubset per material when the combined mesh uses several
                if (materialFaces.size() > 1) {
                    for (const MaterialFaces& mf : materialFaces) {
                        auto [subsetIndex, subset] = usd.addSubset(meshIndex);
                        subset.material = mf.material;
                        subset.faces = mf.faces;
                    }
                    TF_DEBUG_MSG(FILE_FORMAT_OBJ,
                                 "Created %zu subsets for mesh '%s': %zu verts, %zu faces\n",
                                 materialFaces.size(),
                                 mesh.name.c_str(),
                                 mesh.points.size(),
                                 mesh.faces.size());
                } else {
                    // Set material (use the last encountered material for the combined mesh)
                    mesh.material = current_material;
                    TF_DEBUG_MSG(
                      FILE_FORMAT_OBJ,
                      "Combined %zu groups into single mesh '%s': %zu verts, %zu faces\n",
                      o.groups.size(),
                      mesh.name.c_str(),
                      mesh.points.size(),
                      mesh.faces.size());
                }

            } else if (useSeparateGroupsAsMeshes) {
                // Legacy behavior: create a mesh per group
                for (const ObjGroup& g : o.groups) {
                    // Skip empty groups
                    if (g.faces.empty()) {
                        TF_DEBUG_MSG(FILE_FORMAT_OBJ,
                                     "Skipping empty group %s on node %s - %zu verts, %zu faces, "
                                     "%zu indices\n",
                                     g.name.c_str(),
                                     node.name.c_str(),
                                     g.vertices.size(),
                                     g.faces.size(),
                                     g.indices.size());
                        continue;
                    }
                    auto [meshIndex, mesh] = usd.addMesh();
                    node.staticMeshes.push_back(meshIndex);

                    mesh.name = g.name;
                    mesh.doubleSided = true;
                    mesh.faces = g.faces;
                    mesh.indices = g.indices;
                    mesh.points = g.vertices;
                    if (g.uvs.size()) {
                        mesh.uvs.indices = g.uvIndices;
                        mesh.uvs.values = g.uvs;
                        mesh.uvs.interpolation = UsdGeomTokens->faceVarying;
                    }
                    if (g.normals.size()) {
                        mesh.normals.indices = g.normalIndices;
                        mesh.normals.values = g.normals;
                        mesh.normals.interpolation = UsdGeomTokens->faceVarying;
                    }
                    if (g.colors.size()) {
                        auto [colorSetIndex, color] = usd.addColorSet(meshIndex);
                        if (convertToLinear) {
                            VtVec3fArray mutableColors = g.colors;
                            for (auto& c : mutableColors) {
                                c[0] = srgbToLinear(c[0]);
                                c[1] = srgbToLinear(c[1]);
                                c[2] = srgbToLinear(c[2]);
                            }
                            color.values = mutableColors;
                        } else {
                            color.values = g.colors;
                        }
                        color.interpolation = UsdGeomTokens->vertex;
                    }
                    // Set extent.
                    // SetExtent(vertexValues, mesh);
                    if (g.subsets.size() == 0) {
                        mesh.material = g.material;
                    } else if (g.subsets.size() == 1 &&
                               g.faces.size() == g.subsets[0].faces.size()) {
                        mesh.material = g.subsets.back().material;
                    } else {
                        for (const ObjSubset& s : g.subsets) {
                            //    const auto& material = obj.materials[s.material];
                            auto [subsetIndex, subset] = usd.addSubset(meshIndex);
                            subset.material = s.material;
                            subset.faces = s.faces;
                        }
                    }
                    if (mesh.material < 0) {
                        mesh.material = current_material;
                    }
                    current_material = mesh.material;
                }
            }
        }
    }
    return true;
}

}