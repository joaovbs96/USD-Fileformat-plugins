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
#include "gltfImport.h"
#include "debugCodes.h"
#include "gltfAnisotropyASM.h"
#include "gltfAnisotropyOpenPBR.h"
#include "gltfSpecGloss.h"
#include "importGltfContext.h"
#include <cstdio>
#include <fileformatutils/common.h>
#include <fileformatutils/featureFlags.h>
#include <fileformatutils/images.h>
#include <fileformatutils/materials.h>
#include <fileformatutils/neuralAssetsHelper.h>
#include <fileformatutils/usdData.h>
#include <pxr/base/gf/range3f.h>
#include <pxr/base/gf/vec3f.h>
#include <pxr/base/tf/pathUtils.h>
#include <pxr/base/tf/stringUtils.h>

#include <algorithm>
#include <cmath>
#include <set>

using namespace PXR_NS;

namespace adobe::usd {

// search for key in cache. The keys are the texture names and values are the image indexes
int
lookupTexture(const std::unordered_map<std::string, int>& cache, const std::string& key)
{
    const auto& it = cache.find(key);
    return (it != cache.end()) ? it->second : -1;
}

// Set the input data for an image
void
setInputImage(Input& input,
              int imageIndex,
              int uvIndex,
              const TfToken& channel,
              const TfToken& colorspace)
{
    input.image = imageIndex;
    input.value = VtValue();
    input.uvIndex = uvIndex;
    input.wrapS = AdobeTokens->repeat;
    input.wrapT = AdobeTokens->repeat;
    input.channel = channel;
    input.colorspace = colorspace;
}

// Metadata on glTF is found in various fields of the asset entity.
// Metadata on USD will be stored uniformily in the CustomLayerData dictionary.
bool
importMetadata(ImportGltfContext& ctx)
{
    // Version check
    float version = 0.0f;
    try {
        version = std::stof(ctx.gltf->asset.version);
    } catch (const std::exception& e) {
        TF_DEBUG_MSG(FILE_FORMAT_GLTF, "Error: Invalid version. Exception: %s\n", e.what());
        return false;
    }
    if (version < 2.0f) {
        TF_DEBUG_MSG(FILE_FORMAT_GLTF,
                     "Error: glTF version is less than 2.0. Found version: %s\n",
                     ctx.gltf->asset.version.c_str());
        return false;
    }

    // metadata.SetValueAtPath("version", PXR_NS::VtValue(ctx.gltf->asset.version)); // glTF version
    // dropped metadata.SetValueAtPath("minVersion", PXR_NS::VtValue(ctx.gltf->asset.miVersion)); //
    // what is minVersion ?
    for (auto& extra : ctx.gltf->asset.extras.Get<tinygltf::Value::Object>()) {
        ctx.usd->metadata.SetValueAtPath(extra.first,
                                         PXR_NS::VtValue(extra.second.Get<std::string>()));
    }

    // 'generator' could be on both asset.generator and asset.extras["generator"]. Regardless,
    // reference and incorporate into our own. Prioritize `generator` over `extras["generator"]`.
    std::string generator = "Adobe usdGltf 1.0";
    std::string gltfGenerator = "";
    if (!ctx.gltf->asset.generator.empty()) {
        gltfGenerator = ctx.gltf->asset.generator;
    } else if (ctx.gltf->asset.extras.Has("generator")) {
        gltfGenerator = ctx.gltf->asset.extras.Get("generator").Get<std::string>();
    }
    // If the glTF specified a generator, and it's not empty, add it to the USD generator string
    if (!gltfGenerator.empty()) {
        generator += "; glTF generator: " + gltfGenerator;
    }
    ctx.usd->metadata.SetValueAtPath("generator", PXR_NS::VtValue(generator));

    // 'copyright' could be on both asset.copyright and asset.extras["copyright"]. Give priority to
    // the former.
    if (!ctx.gltf->asset.copyright.empty()) {
        ctx.usd->metadata.SetValueAtPath("copyright", PXR_NS::VtValue(ctx.gltf->asset.copyright));
    }

    return true;
}

void
importCameras(ImportGltfContext& ctx)
{
    ctx.usd->cameras.resize(ctx.gltf->cameras.size());
    for (size_t i = 0; i < ctx.gltf->cameras.size(); i++) {
        const tinygltf::Camera& gCamera = ctx.gltf->cameras[i];
        Camera& usdCamera = ctx.usd->cameras[i];
        GfCamera& uCamera = usdCamera.camera;
        usdCamera.displayName = gCamera.name;
        // Camera prims are named after their nodes and one camera can be used by several nodes,
        // so the glTF camera index is kept, as the key path gltf:cameraIndex, to find a camera by
        // its index in the file.
        usdCamera.customProperties["gltf"] =
          VtValue(VtDictionary{ { "cameraIndex", VtValue(static_cast<int>(i)) } });
        if (gCamera.type == "perspective") {
            uCamera.SetProjection(GfCamera::Perspective);
            uCamera.SetClippingRange(
              GfRange1f(gCamera.perspective.znear, gCamera.perspective.zfar));
            uCamera.SetPerspectiveFromAspectRatioAndFieldOfView(gCamera.perspective.aspectRatio,
                                                                gCamera.perspective.yfov * rad2deg,
                                                                GfCamera::FOVVertical,
                                                                36 // TODO define better default
            );
            usdCamera.f = uCamera.GetFocalLength();
            usdCamera.nearZ = gCamera.perspective.znear;
            usdCamera.farZ = gCamera.perspective.zfar;
            usdCamera.fov = gCamera.perspective.yfov;
            usdCamera.aspectRatio = gCamera.perspective.aspectRatio;
        } else {
            uCamera.SetProjection(GfCamera::Orthographic);
            uCamera.SetClippingRange(
              GfRange1f(gCamera.orthographic.znear, gCamera.orthographic.zfar));
            float aspectRatio = gCamera.orthographic.xmag / gCamera.orthographic.ymag;

            // xmag and ymag are half the width and height of the view
            uCamera.SetOrthographicFromAspectRatioAndSize(
              aspectRatio, 2.0f * gCamera.orthographic.xmag, GfCamera::FOVHorizontal);
            uCamera.SetFocusDistance(gCamera.orthographic.xmag);
            usdCamera.projection = GfCamera::Orthographic;
            usdCamera.fov = 36.0f;
            usdCamera.aspectRatio = aspectRatio;
            usdCamera.f = uCamera.GetFocalLength();
            usdCamera.nearZ = gCamera.orthographic.znear;
            usdCamera.farZ = gCamera.orthographic.zfar;
        }
        usdCamera.horizontalAperture = uCamera.GetHorizontalAperture();
        usdCamera.verticalAperture = uCamera.GetVerticalAperture();
        TF_DEBUG_MSG(FILE_FORMAT_GLTF, "gltf::import camera\n");
    }
}

bool
readDoubleValue(const tinygltf::Value& val, double& value)
{
    if (val.IsNumber()) {
        value = val.GetNumberAsDouble();
        return true;
    }

    return false;
}

bool
readDoubleArray(const tinygltf::Value& arrayVal, double* array, int arraySize)
{
    if (!arrayVal.IsArray() || static_cast<int>(arrayVal.ArrayLen()) != arraySize) {
        return false;
    }

    for (int idx = 0; idx < arraySize; ++idx) {
        const tinygltf::Value& elemVal = arrayVal.Get(idx);
        if (elemVal.IsNumber()) {
            array[idx] = elemVal.GetNumberAsDouble();
        }
    }

    return true;
}

bool
readExtensionMap(const tinygltf::Value& obj, tinygltf::ExtensionMap& extensions)
{
    if (!obj.IsObject()) {
        return false;
    }

    for (const std::string& key : obj.Keys()) {
        extensions[key] = obj.Get(key);
    }

    return true;
}

bool
readTextureInfo(const tinygltf::Value& val, tinygltf::TextureInfo& textureInfo)
{
    if (!val.IsObject()) {
        return false;
    }

    if (const tinygltf::Value& idxVal = val.Get("index"); idxVal.IsInt()) {
        textureInfo.index = idxVal.GetNumberAsInt();
    } else {
        return false;
    }

    if (const tinygltf::Value& tcVal = val.Get("texCoord"); tcVal.IsInt()) {
        textureInfo.texCoord = tcVal.GetNumberAsInt();
    }

    textureInfo.extras = val.Get("extras");
    readExtensionMap(val.Get("extensions"), textureInfo.extensions);

    return true;
}

bool
readNormalTextureInfo(const tinygltf::Value& val, tinygltf::NormalTextureInfo& normalTextureInfo)
{
    if (!val.IsObject()) {
        return false;
    }

    if (const tinygltf::Value& idxVal = val.Get("index"); idxVal.IsInt()) {
        normalTextureInfo.index = idxVal.GetNumberAsInt();
    } else {
        return false;
    }

    if (const tinygltf::Value& tcVal = val.Get("texCoord"); tcVal.IsInt()) {
        normalTextureInfo.texCoord = tcVal.GetNumberAsInt();
    }

    if (const tinygltf::Value& scaleVal = val.Get("scale"); scaleVal.IsNumber()) {
        normalTextureInfo.scale = scaleVal.GetNumberAsDouble();
    }

    normalTextureInfo.extras = val.Get("extras");
    readExtensionMap(val.Get("extensions"), normalTextureInfo.extensions);

    return true;
}

// Scales the texture of an input by its factor. An input whose texture could not be imported
// takes the factor as its value instead.
void
importScale1(Input& input, double factor)
{
    if (input.image < 0) {
        input.value = static_cast<float>(factor);
    } else if (factor != 1) {
        input.scale = GfVec4f(factor, factor, factor, factor);
    }
}

void
importScale3(Input& input, const double* factor, double mult = 1.0)
{
    if (input.image < 0) {
        input.value = GfVec3f(mult * factor[0], mult * factor[1], mult * factor[2]);
    } else if (factor[0] != 1 || factor[1] != 1 || factor[2] != 1 || mult != 1.0) {
        input.scale = GfVec4f(mult * factor[0], mult * factor[1], mult * factor[2], mult);
    }
}

void
importValue1(Input& input, double value)
{
    input.value = static_cast<float>(value);
}

void
importValue3(Input& input, const double* value, double mult = 1.0)
{
    input.value = GfVec3f(mult * value[0], mult * value[1], mult * value[2]);
}

bool
isInputUsed(const Input& input)
{
    return input.image >= 0 || !input.value.IsEmpty();
}

void
appendTranslatedImagesToUsdData(ImportGltfContext& ctx,
                                InputTranslator& inputTranslator,
                                const std::vector<Input*>& translatedInputs)
{
    std::vector<ImageAsset>& translatedImages = inputTranslator.getImages();
    if (translatedImages.empty()) {
        return;
    }

    const int imageIndexOffset = static_cast<int>(ctx.usd->images.size());
    ctx.usd->images.insert(ctx.usd->images.end(), translatedImages.begin(), translatedImages.end());

    for (Input* input : translatedInputs) {
        if (input != nullptr && input->image >= 0) {
            input->image += imageIndexOffset;
        }
    }
}

void
copyBaseSurfaceToCoat(ImportGltfContext& ctx,
                      OpenPbrMaterial& material,
                      const Input& weight,
                      const Input& color,
                      bool diffuseLobe)
{
    const bool coatAlreadyInUse = isInputUsed(material.coat_weight);
    const Input existingCoatWeight = material.coat_weight;
    const Input existingCoatRoughness = material.coat_roughness;
    const Input existingCoatIor = material.coat_ior;
    const Input existingCoatRoughnessAnisotropy = material.coat_roughness_anisotropy;
    const Input existingCoatNormal = material.geometry_coat_normal;
    const Input existingCoatTangent = material.geometry_coat_tangent;
    const Input incomingCoatRoughness = material.specular_roughness;
    const Input incomingCoatIor = material.specular_ior;
    const Input incomingCoatRoughnessAnisotropy = material.specular_roughness_anisotropy;
    const Input incomingCoatNormal = material.geometry_normal;
    const Input incomingCoatTangent = material.geometry_tangent;

    if (coatAlreadyInUse) {
        // Blend coat properties using:
        //   new_coat_color  = lerp(white, existing_coat_color, existing_coat_weight)
        //                   * lerp(white, color, weight)
        //
        // lerpA and lerpB are marked intermediate=true so they are stored as decoded pixels
        // inside the translator (mImagesSrc) and never appended to ctx.usd->images.
        // Only coat_weight and coat_color need to persist beyond the translator.
        std::vector<ImageAsset> translatorImages = ctx.usd->images;
        InputTranslator inputTranslator(true, translatorImages, DEBUG_TAG);
        std::vector<Input*> translatedInputs;

        material.coat_weight = Input{ VtValue(1.0f) };
        material.coat_darkening = Input{ VtValue(0.0f) };

        Input white;
        white.value = GfVec3f(1.0f, 1.0f, 1.0f);

        Input coatColorFromExisting; // lerp(white, existing_coat_color, existing_coat_weight) —
                                     // intermediate
        if (!inputTranslator.translateLerp("coatColorFromExisting",
                                           white,
                                           material.coat_color,
                                           existingCoatWeight,
                                           coatColorFromExisting,
                                           true,
                                           true)) {
            coatColorFromExisting = material.coat_color;
        }
        Input coatColorFromTransmission; // lerp(white, color, weight) — intermediate
        if (!inputTranslator.translateLerp("coatColorFromTransmission",
                                           white,
                                           color,
                                           weight,
                                           coatColorFromTransmission,
                                           true,
                                           true)) {
            coatColorFromTransmission = color;
        }

        if (inputTranslator.translateProduct("coatColorMerged",
                                             coatColorFromExisting,
                                             coatColorFromTransmission,
                                             material.coat_color,
                                             false,
                                             true)) {
            translatedInputs.push_back(&material.coat_color);
        } else {
            material.coat_color = isInputUsed(coatColorFromExisting) ? coatColorFromExisting
                                                                     : coatColorFromTransmission;
        }

        // Blends two coat inputs using existingCoatWeight as the lerp factor. When an input
        // is not in use, its respective default is substituted. Empty defaults work for
        // normals/tangents since translateLerp short-circuits to translateDirect when one side
        // is empty.
        auto mergeCoatInput = [&](const std::string& name,
                                  const Input& existingInput,
                                  const Input& incomingInput,
                                  Input& outputInput,
                                  const Input& defaultExisting,
                                  const Input& defaultIncoming) {
            const Input& effExisting = isInputUsed(existingInput) ? existingInput : defaultExisting;
            const Input& effIncoming = isInputUsed(incomingInput) ? incomingInput : defaultIncoming;

            if (inputTranslator.translateLerp(
                  name, effIncoming, effExisting, existingCoatWeight, outputInput)) {
                // TF_DEBUG_MSG(FILE_FORMAT_GLTF, "  → lerped to image[%d]\n", outputInput.image);
                translatedInputs.push_back(&outputInput);
            } else {
                TF_DEBUG_MSG(FILE_FORMAT_GLTF,
                             "  → translateLerp failed, falling back to effective incoming\n");
                outputInput = effIncoming;
            }
        };

        mergeCoatInput("coatRoughnessMerged",
                       existingCoatRoughness,
                       incomingCoatRoughness,
                       material.coat_roughness,
                       Input{ VtValue(0.0f) },
                       Input{ VtValue(0.3f) });
        mergeCoatInput("coatRoughnessAnisotropyMerged",
                       existingCoatRoughnessAnisotropy,
                       incomingCoatRoughnessAnisotropy,
                       material.coat_roughness_anisotropy,
                       Input{ VtValue(0.0f) },
                       Input{ VtValue(0.0f) });
        mergeCoatInput("coatIorMerged",
                       existingCoatIor,
                       incomingCoatIor,
                       material.coat_ior,
                       Input{ VtValue(1.6f) },
                       Input{ VtValue(1.5f) });

        // Normal maps are stored in texture-encoded form: (0.5, 0.5, 1.0) represents the
        // flat tangent-space normal (0,0,1) before the scale/bias decode of (2,-1) is applied.
        // Tangent maps use the OpenPBR convention: x=(cos+1)/2, y=(sin+1)/2, z=0.5, so
        // (1.0, 0.5, 0.5) represents a zero-rotation tangent pointing along +X.
        const Input defaultNormal{ VtValue(GfVec3f(0.5f, 0.5f, 1.0f)) };
        const Input defaultTangent{ VtValue(GfVec3f(1.0f, 0.5f, 0.5f)) };
        mergeCoatInput("coatNormalMerged",
                       existingCoatNormal,
                       incomingCoatNormal,
                       material.geometry_coat_normal,
                       defaultNormal,
                       defaultNormal);
        mergeCoatInput("coatTangentMerged",
                       existingCoatTangent,
                       incomingCoatTangent,
                       material.geometry_coat_tangent,
                       defaultTangent,
                       defaultTangent);

        appendTranslatedImagesToUsdData(ctx, inputTranslator, translatedInputs);
    } else {
        material.coat_color = color;
        material.coat_weight = weight;
        material.coat_roughness = material.specular_roughness;
        material.coat_roughness_anisotropy = material.specular_roughness_anisotropy;
        material.geometry_coat_normal = material.geometry_normal;
        material.geometry_coat_tangent = material.geometry_tangent;
        // Use the same IOR for the coat as the specular layer to try to match
        // the original reflection as closely as possible.
        material.coat_ior = material.specular_ior;
        material.coat_darkening.value = 0.0f;
    }
}

// For thin-walled materials, both the surface-tinting for transmission and diffuse transmission can
// be converted directly to the transmission and subsurface slabs in OpenPBR. In volume rendering
// (i.e. not thin-walled), OpenPBR only supports surface-level tinting in the transmission slab and
// only when transmission_depth is 0.0. Otherwise, we need to move the surface tinting to the coat
// layer to preserve it.
void
handleSurfaceGltfSurfaceTintingForOpenPBR(ImportGltfContext& ctx,
                                          OpenPbrMaterial& material,
                                          Input& diffuse_transmission_color,
                                          bool hasTransmission,
                                          bool hasSubsurface)
{
    const bool thinWalled = material.geometry_thin_walled.value.IsHolding<bool>()
                              ? material.geometry_thin_walled.value.UncheckedGet<bool>()
                              : true;

    if (hasSubsurface && isInputUsed(diffuse_transmission_color)) {
        if (thinWalled) {
            // OpenPBR does not have a dedicated diffuse transmission lobe in volume
            // rendering. However, when thin_walled is true, the subsurface slab diffusely
            // transmits light and the subsurface color acts as a tint on that transmission.
            material.subsurface_color = diffuse_transmission_color;
            material.subsurface_scatter_anisotropy.value =
              1.0f; // diffuse transmission forward-scatters the diffuse hemisphere
        } else {
            // The material is volumetric and we have surface tinting, so we need to move that
            // tinting to the coat layer to preserve it. This also lets us use a fully rough base
            // surface to model the diffuse transmission.
            copyBaseSurfaceToCoat(
              ctx, material, material.subsurface_weight, diffuse_transmission_color, true);
            material.subsurface_scatter_anisotropy.value = 1.0f;
        }
    }
    // If the material has transmission, we need to use the base color to tint the transmission.
    if (hasTransmission) {
        // If the material is thin-walled or has no attenuation depth, we can use the base color as
        // the transmission color directly.
        if (thinWalled || !isInputUsed(material.transmission_depth) ||
            (material.transmission_depth.value.IsHolding<float>() &&
             material.transmission_depth.value.UncheckedGet<float>() == 0.0f)) {
            material.transmission_color = material.base_color;
            importValue1(material.transmission_depth, 0.0f);
        } else if (isInputUsed(material.base_color) &&
                   (!material.base_color.value.IsHolding<GfVec3f>() ||
                    (material.base_color.value.IsHolding<GfVec3f>() &&
                     material.base_color.value.UncheckedGet<GfVec3f>() !=
                       GfVec3f(1.0f, 1.0f, 1.0f)))) {
            // Otherwise, we have volumetric attenuation so we need to use the coat layer to
            // preserve the base color tinting of glTF.
            const bool generatedCoat = material.coat_weight.isEmpty();
            copyBaseSurfaceToCoat(
              ctx, material, material.transmission_weight, material.base_color, false);
            material.clearcoatModelsTransmissionTint = generatedCoat;
        }
    }
}

bool
importWebPTextureSource(const tinygltf::ExtensionMap& extensions, int* imageIndex)
{
    if (auto extIt = extensions.find("EXT_texture_webp"); extIt != extensions.end()) {
        const tinygltf::Value& webpExt = extIt->second;
        if (const tinygltf::Value& sourceVal = webpExt.Get("source"); sourceVal.IsInt()) {
            *imageIndex = sourceVal.GetNumberAsInt();
            return true;
        }
    }

    return false;
}

bool
importBasisuTextureSource(const tinygltf::ExtensionMap& extensions, int* imageIndex)
{
    if (auto extIt = extensions.find("KHR_texture_basisu"); extIt != extensions.end()) {
        const tinygltf::Value& basisuExt = extIt->second;
        if (const tinygltf::Value& sourceVal = basisuExt.Get("source"); sourceVal.IsInt()) {
            *imageIndex = sourceVal.GetNumberAsInt();
            return true;
        }
    }

    return false;
}

int
importImage(ImportGltfContext& ctx,
            int textureIndex,
            const std::string& materialName,
            const std::string& imageName)
{
    // Validate texture index to prevent out-of-bounds access
    if (textureIndex < 0 || static_cast<size_t>(textureIndex) >= ctx.gltf->textures.size()) {
        TF_WARN("Invalid texture index %d for material '%s' (valid range: 0-%zu)",
                textureIndex,
                materialName.c_str(),
                ctx.gltf->textures.size() - 1);
        return -1;
    }

    // Check the cache on the context if we've processed this texture before
    auto [it, inserted] = ctx.imageMap.insert({ textureIndex, -1 });
    if (!inserted) {
        return it->second;
    }

    auto [usdImageIndex, usdImage] = ctx.usd->addImage();
    const tinygltf::Texture& texture = ctx.gltf->textures[textureIndex];
    int imageIndex = texture.source;
    // A KTX2 image is preferred over the fallback source. It is passed through undecoded, so
    // reading it is left to the consumer of the texture.
    importBasisuTextureSource(texture.extensions, &imageIndex);
    if (imageIndex < 0) {
        importWebPTextureSource(texture.extensions, &imageIndex);
    }
    if (imageIndex < 0) {
        TF_DEBUG_MSG(FILE_FORMAT_GLTF,
                     "For material %s: texture %d without a valid source image\n",
                     materialName.c_str(),
                     textureIndex);
        return -1;
    }
    // Validate image index to prevent out-of-bounds array access
    if (static_cast<size_t>(imageIndex) >= ctx.gltf->images.size()) {
        TF_WARN("Invalid image index %d for texture %d in material '%s' (valid range: 0-%zu)",
                imageIndex,
                textureIndex,
                materialName.c_str(),
                ctx.gltf->images.size() - 1);
        return -1;
    }
    const tinygltf::Image& image = ctx.gltf->images[imageIndex];
    // An image that could not be loaded, like a missing file, is ignored, so its input keeps only
    // its factor
    if (image.image.empty()) {
        TF_WARN("Image %d of material '%s' could not be loaded and is ignored for %s",
                imageIndex,
                materialName.c_str(),
                imageName.c_str());
        return -1;
    }

    const std::string uriStem = TfStringGetBeforeSuffix(TfGetBaseName(image.uri));
    const std::string uriExtension = TfStringToLower(TfGetExtension(image.uri));
    // Add uri to list of filenames exported as metadata
    if (!image.uri.empty()) {
        ctx.filenames.push_back(image.uri);
    }
    usdImage.name = !image.name.empty() ? image.name
                    : !uriStem.empty()  ? uriStem
                                        : materialName + "_" + imageName;

    removeBrackets(usdImage.name);
    ctx.uniqueImageNameEnforcer.enforceUniqueness(usdImage.name);
    usdImage.uri = usdImage.name;

    if (uriExtension == "png" || image.mimeType == "image/png") {
        usdImage.format = ImageFormatPng;
        usdImage.uri += ".png";
    } else if (uriExtension == "jpg" || uriExtension == "jpeg" || image.mimeType == "image/jpg" ||
               image.mimeType == "image/jpeg") {
        usdImage.format = ImageFormatJpg;
        usdImage.uri += ".jpg";
    } else if (uriExtension == "webp" || image.mimeType == "image/webp") {
        usdImage.format = ImageFormatWebp;
        usdImage.uri += ".webp";
    } else if (uriExtension == "ktx2" || image.mimeType == "image/ktx2") {
        usdImage.format = ImageFormatKtx2;
        usdImage.uri += ".ktx2";
    } else {
        TF_DEBUG_MSG(
          FILE_FORMAT_GLTF, "Could not read image with extension %s\n", uriExtension.c_str());
        return -1;
    }
    // make a copy of the image data
    usdImage.image = image.image;
    // Cache the new USD image index
    it->second = usdImageIndex;
    return usdImageIndex;
}

TfToken
getMipMapCode(int filter)
{
    switch (filter) {
        case TINYGLTF_TEXTURE_FILTER_NEAREST:
            return AdobeTokens->nearest;
        case TINYGLTF_TEXTURE_FILTER_LINEAR:
            return AdobeTokens->linear;
        case TINYGLTF_TEXTURE_FILTER_NEAREST_MIPMAP_NEAREST:
            return AdobeTokens->nearestMipmapNearest;
        case TINYGLTF_TEXTURE_FILTER_LINEAR_MIPMAP_NEAREST:
            return AdobeTokens->linearMipmapNearest;
        case TINYGLTF_TEXTURE_FILTER_NEAREST_MIPMAP_LINEAR:
            return AdobeTokens->nearestMipmapLinear;
        case TINYGLTF_TEXTURE_FILTER_LINEAR_MIPMAP_LINEAR:
            return AdobeTokens->linearMipmapLinear;
        default:
            return AdobeTokens->linear;
    }
}

// Note, if a single texture channel is read from a RGB texture, like in the case of of reading the
// roughness channel from a metalRoughness texture, the texture reader needs to be marked as
// reading from a "raw" color space instead of sRGB. The same is true for reading normal maps
bool
importTexture(const tinygltf::Model* gltf,
              int imageIndex,
              int textureIndex,
              int uvIndex,
              Input& input,
              const TfToken& channel,
              const TfToken& colorSpace)
{
    // Validate texture index to prevent out-of-bounds array access
    if (textureIndex < 0 || static_cast<size_t>(textureIndex) >= gltf->textures.size()) {
        // Invalid texture index - skip texture import silently
        // (importImage already logged a warning)
        return false;
    }
    if (imageIndex < 0) {
        return false;
    }
    const tinygltf::Texture& texture = gltf->textures[textureIndex];
    int samplerIndex = texture.sampler;
    if (samplerIndex >= 0 && static_cast<size_t>(samplerIndex) < gltf->samplers.size()) {
        tinygltf::Sampler sampler = gltf->samplers[samplerIndex];
        switch (sampler.wrapS) {
            case TINYGLTF_TEXTURE_WRAP_REPEAT:
                input.wrapS = AdobeTokens->repeat;
                break;
            case TINYGLTF_TEXTURE_WRAP_CLAMP_TO_EDGE:
                input.wrapS = AdobeTokens->clamp;
                break;
            case TINYGLTF_TEXTURE_WRAP_MIRRORED_REPEAT:
                input.wrapS = AdobeTokens->mirror;
                break;
            default:
                input.wrapS = AdobeTokens->repeat;
                break;
        }
        switch (sampler.wrapT) {
            case TINYGLTF_TEXTURE_WRAP_REPEAT:
                input.wrapT = AdobeTokens->repeat;
                break;
            case TINYGLTF_TEXTURE_WRAP_CLAMP_TO_EDGE:
                input.wrapT = AdobeTokens->clamp;
                break;
            case TINYGLTF_TEXTURE_WRAP_MIRRORED_REPEAT:
                input.wrapT = AdobeTokens->mirror;
                break;
            default:
                input.wrapT = AdobeTokens->repeat;
                break;
        }

        input.minFilter = getMipMapCode(sampler.minFilter);
        input.magFilter = getMipMapCode(sampler.magFilter);

    } else {
        // The GLTF spec defaults to 'repeat' and we need to explicitly set that, since the default
        // in USD is 'black' (technically 'useMetadata')
        input.wrapS = AdobeTokens->repeat;
        input.wrapT = AdobeTokens->repeat;
        input.minFilter = AdobeTokens->linear;
        input.magFilter = AdobeTokens->linear;
    }
    input.image = imageIndex;
    input.uvIndex = uvIndex;
    input.channel = channel;
    if (channel == AdobeTokens->a) {
        // Note, the alpha channel should never get the sRGB transformation, so specifying raw
        // is redundant. Currently it also causes issues when we read color and opacity from the
        // same texture and the texture is tagged differently. Once that is resolved, there should
        // be no issue authoring the color space for alpha again.
    } else {
        input.colorspace = colorSpace;
    }
    return true;
}

bool
importTextureTransform(const tinygltf::ExtensionMap& extensions, Input& input)
{
    auto posIt = extensions.find("KHR_texture_transform");
    if (posIt == extensions.end()) {
        return true;
    }

    const tinygltf::Value& value = posIt->second;

    // When present, the extension's texCoord overrides the texture info's texCoord
    const tinygltf::Value& texCoord = value.Get("texCoord");
    if (texCoord.IsInt() && texCoord.Get<int>() >= 0) {
        input.uvIndex = texCoord.Get<int>();
    }

    const tinygltf::Value& rotation = value.Get("rotation");
    const tinygltf::Value& scale = value.Get("scale");
    const tinygltf::Value& offset = value.Get("offset");

    double theta = 0.0;
    if (rotation.IsNumber()) {
        theta = rotation.GetNumberAsDouble();
    }
    double sx = 1.0;
    double sy = 1.0;
    if (scale.IsArray() && scale.ArrayLen() == 2) {
        sx = scale.Get(0).GetNumberAsDouble();
        sy = scale.Get(1).GetNumberAsDouble();
    }
    double tx = 0.0;
    double ty = 0.0;
    if (offset.IsArray() && offset.ArrayLen() == 2) {
        tx = offset.Get(0).GetNumberAsDouble();
        ty = offset.Get(1).GetNumberAsDouble();
    }

    // KHR_texture_transform maps tc = offset + Rk(a)·S(s)·uv with Rk(a) = [[cos a, sin a],
    // [-sin a, cos a]] (see utils/README.md). With the mesh V flip, the equivalent UsdTransform2d
    // keeps the rotation and scale and moves the translation to (tx + sy·sin a, 1 - ty - sy·cos a).
    const double rotationDegrees = theta * rad2deg;
    const double ux = tx + sy * std::sin(theta);
    const double uy = 1.0 - ty - sy * std::cos(theta);
    if (!fitsInFloat(rotationDegrees) || !fitsInFloat(sx) || !fitsInFloat(sy) || !fitsInFloat(ux) ||
        !fitsInFloat(uy)) {
        TF_WARN("Ignoring KHR_texture_transform that can't be represented as a UsdTransform2d");
        return true;
    }
    input.uvRotation = static_cast<float>(rotationDegrees);
    input.uvScale = GfVec2f(static_cast<float>(sx), static_cast<float>(sy));
    input.uvTranslation = GfVec2f(static_cast<float>(ux), static_cast<float>(uy));
    return true;
}

void
importInput(ImportGltfContext& ctx,
            const std::string& materialName,
            const std::string& inputName,
            Input& input,
            const tinygltf::TextureInfo& texture,
            const TfToken& channels,
            const double* factor = nullptr,
            const double defaultFactor = 0.0)
{
    if (channels == AdobeTokens->rgb) {
        TF_CODING_ERROR("importInput can only be used for single channel textures: %s %s %s",
                        materialName.c_str(),
                        inputName.c_str(),
                        channels.GetText());
        return;
    }

    if (texture.index >= 0) {
        int imageIndex = importImage(ctx, texture.index, materialName, inputName);
        // Single channel texture reads are always in the "raw" color space and not sRGB
        importTexture(
          ctx.gltf, imageIndex, texture.index, texture.texCoord, input, channels, AdobeTokens->raw);
        importTextureTransform(texture.extensions, input);
        if (factor != nullptr) {
            importScale1(input, *factor);
        }
    } else if (factor != nullptr) {
        if (*factor != defaultFactor) {
            importValue1(input, *factor);
        }
    }
}

void
importColorInput(ImportGltfContext& ctx,
                 const std::string& materialName,
                 const std::string& inputName,
                 Input& input,
                 const tinygltf::TextureInfo& texture,
                 const double factor[3],
                 const double defaultFactor = 0.0)
{
    if (texture.index >= 0) {
        int imageIndex = importImage(ctx, texture.index, materialName, inputName);
        // Color inputs are always read as sRGB
        importTexture(ctx.gltf,
                      imageIndex,
                      texture.index,
                      texture.texCoord,
                      input,
                      AdobeTokens->rgb,
                      AdobeTokens->sRGB);
        importTextureTransform(texture.extensions, input);
        importScale3(input, factor);
    } else if (factor[0] != defaultFactor || factor[1] != defaultFactor ||
               factor[2] != defaultFactor) {
        importValue3(input, factor);
    }
}

void
importNormalInput(ImportGltfContext& ctx,
                  const std::string& materialName,
                  const std::string& inputName,
                  Input& input,
                  const tinygltf::NormalTextureInfo& texture)
{
    if (texture.index >= 0) {
        int imageIndex = importImage(ctx, texture.index, materialName, inputName);
        // Normal maps should not get the sRGB treatment and hence should be read as "raw"
        importTexture(ctx.gltf,
                      imageIndex,
                      texture.index,
                      texture.texCoord,
                      input,
                      AdobeTokens->rgb,
                      AdobeTokens->raw);
        importTextureTransform(texture.extensions, input);
        // Note, while the normal scale usually works, the official usdchecker will flag
        // scale and bias that are not 2 and -1 for normal map texture readers
        // https://github.com/PixarAnimationStudios/USD/blob/release/pxr/usd/usdUtils/complianceChecker.py#L568
        const double scale = texture.scale;
        input.scale = GfVec4f(2 * scale, 2 * scale, 2 * scale, 1);
        input.bias = GfVec4f(-1 * scale, -1 * scale, -1 * scale, 0);
    }
}

void
applyInputMultiplier(Input& input, const GfVec3f& mult)
{
    if (input.image >= 0) {
        input.scale[0] *= mult[0];
        input.scale[1] *= mult[1];
        input.scale[2] *= mult[2];
    } else if (input.value.IsHolding<GfVec3f>()) {
        const GfVec3f& value = input.value.UncheckedGet<GfVec3f>();
        input.value = GfVec3f(mult[0] * value[0], mult[1] * value[1], mult[2] * value[2]);
    } else {
        input.value = mult;
    }
}

struct Clearcoat
{
    double factor = 0.0;
    tinygltf::TextureInfo texture; // r channel
    double roughnessFactor = 0.0;
    tinygltf::TextureInfo roughnessTexture;    // g channel
    tinygltf::NormalTextureInfo normalTexture; // rgb channels
};

bool
importClearcoat(const tinygltf::ExtensionMap& extensions, Clearcoat* clearcoat)
{
    auto extIt = extensions.find("KHR_materials_clearcoat");
    if (extIt != extensions.end()) {
        const tinygltf::Value& coatExt = extIt->second;
        readDoubleValue(coatExt.Get("clearcoatFactor"), clearcoat->factor);
        readTextureInfo(coatExt.Get("clearcoatTexture"), clearcoat->texture);
        readDoubleValue(coatExt.Get("clearcoatRoughnessFactor"), clearcoat->roughnessFactor);
        readTextureInfo(coatExt.Get("clearcoatRoughnessTexture"), clearcoat->roughnessTexture);
        readNormalTextureInfo(coatExt.Get("clearcoatNormalTexture"), clearcoat->normalTexture);
        return true;
    }

    return false;
}

struct Coat
{
    double factor = 0.0;
    tinygltf::TextureInfo texture; // r channel
    double roughnessFactor = 0.0;
    tinygltf::TextureInfo roughnessTexture;    // g channel
    tinygltf::NormalTextureInfo normalTexture; // rgb channels
    double ior = 1.5;
    double colorFactor[3] = { 1.0, 1.0, 1.0 };
    tinygltf::TextureInfo colorTexture; // rgb channels
    double darkeningFactor = 1.0;
    double anisotropyStrength = 0.0;
    double anisotropyRotation = 0.0;
    tinygltf::TextureInfo anisotropyTexture; // b channel
};

bool
importCoat(const tinygltf::ExtensionMap& extensions, Coat* coat, const std::string& materialName)
{
    auto extIt = extensions.find("KHR_materials_coat");
    if (extIt != extensions.end()) {
        const tinygltf::Value& coatExt = extIt->second;
        readDoubleValue(coatExt.Get("coatFactor"), coat->factor);
        readTextureInfo(coatExt.Get("coatTexture"), coat->texture);
        readDoubleValue(coatExt.Get("coatRoughnessFactor"), coat->roughnessFactor);
        readTextureInfo(coatExt.Get("coatRoughnessTexture"), coat->roughnessTexture);
        readNormalTextureInfo(coatExt.Get("coatNormalTexture"), coat->normalTexture);
        double coatIor = coat->ior; // preserve default
        readDoubleValue(coatExt.Get("coatIor"), coatIor);
        // Per spec, IOR must be >= 1.0
        if (coatIor >= 1.0) {
            coat->ior = coatIor;
        } else {
            TF_WARN("Material '%s': Skipping invalid IOR value %f in KHR_materials_coat (must be "
                    ">= 1.0)",
                    materialName.c_str(),
                    coatIor);
        }
        readDoubleArray(coatExt.Get("coatColorFactor"), coat->colorFactor, 3);
        readTextureInfo(coatExt.Get("coatColorTexture"), coat->colorTexture);
        readDoubleValue(coatExt.Get("coatDarkeningFactor"), coat->darkeningFactor);
        readDoubleValue(coatExt.Get("coatAnisotropyStrength"), coat->anisotropyStrength);
        readDoubleValue(coatExt.Get("coatAnisotropyRotation"), coat->anisotropyRotation);
        readTextureInfo(coatExt.Get("coatAnisotropyTexture"), coat->anisotropyTexture);
        return true;
    }

    return false;
}

bool
importEmissionStrength(const tinygltf::ExtensionMap& extensions, double* emissiveStrength)
{
    if (auto extIt = extensions.find("KHR_materials_emissive_strength");
        extIt != extensions.end()) {
        const tinygltf::Value& emissiveStrengthExt = extIt->second;
        readDoubleValue(emissiveStrengthExt.Get("emissiveStrength"), *emissiveStrength);
        return true;
    }
    return false;
}

bool
importIor(const tinygltf::ExtensionMap& extensions, double* ior, const std::string& materialName)
{
    if (auto extIt = extensions.find("KHR_materials_ior"); extIt != extensions.end()) {
        const tinygltf::Value& iorExt = extIt->second;
        double iorValue = *ior; // preserve default
        readDoubleValue(iorExt.Get("ior"), iorValue);
        // Per KHR_materials_ior spec, IOR must be >= 1.0
        if (iorValue >= 1.0) {
            *ior = iorValue;
        } else {
            TF_WARN("Material '%s': Skipping invalid IOR value %f in KHR_materials_ior (must be >= "
                    "1.0)",
                    materialName.c_str(),
                    iorValue);
        }
        return true;
    }
    return false;
}

struct Fuzz
{
    double factor = 0.0;
    tinygltf::TextureInfo texture;      // r channel
    tinygltf::TextureInfo colorTexture; // rgb channels
    double colorFactor[3] = { 1.0, 1.0, 1.0 };
    double roughnessFactor = 0.5;
    tinygltf::TextureInfo roughnessTexture; // a channel
};

bool
importFuzz(const tinygltf::ExtensionMap& extensions, Fuzz* fuzz)
{
    auto extIt = extensions.find("KHR_materials_fuzz");
    if (extIt != extensions.end()) {
        const tinygltf::Value& fuzzExt = extIt->second;
        readDoubleValue(fuzzExt.Get("fuzzFactor"), fuzz->factor);
        readTextureInfo(fuzzExt.Get("fuzzTexture"), fuzz->texture);
        readTextureInfo(fuzzExt.Get("fuzzColorTexture"), fuzz->colorTexture);
        readDoubleArray(fuzzExt.Get("fuzzColorFactor"), fuzz->colorFactor, 3);
        readDoubleValue(fuzzExt.Get("fuzzRoughnessFactor"), fuzz->roughnessFactor);
        readTextureInfo(fuzzExt.Get("fuzzRoughnessTexture"), fuzz->roughnessTexture);
        return true;
    }

    return false;
}

struct Sheen
{
    double colorFactor[3] = { 0.0, 0.0, 0.0 };
    tinygltf::TextureInfo colorTexture; // rgb channels
    double roughnessFactor = 0.0;
    tinygltf::TextureInfo roughnessTexture; // a channel
};

bool
importSheen(const tinygltf::ExtensionMap& extensions, Sheen* sheen)
{
    auto extIt = extensions.find("KHR_materials_sheen");
    if (extIt != extensions.end()) {
        const tinygltf::Value& sheenExt = extIt->second;
        readDoubleArray(sheenExt.Get("sheenColorFactor"), sheen->colorFactor, 3);
        readTextureInfo(sheenExt.Get("sheenColorTexture"), sheen->colorTexture);
        readDoubleValue(sheenExt.Get("sheenRoughnessFactor"), sheen->roughnessFactor);
        readTextureInfo(sheenExt.Get("sheenRoughnessTexture"), sheen->roughnessTexture);
        return true;
    }

    return false;
}

struct Specular
{
    double factor = 1.0;
    tinygltf::TextureInfo texture; // a channel
    double colorFactor[3] = { 1.0, 1.0, 1.0 };
    tinygltf::TextureInfo colorTexture; // rgb channels
};

bool
importSpecular(const tinygltf::ExtensionMap& extensions, Specular* specular)
{
    auto extIt = extensions.find("KHR_materials_specular");
    if (extIt != extensions.end()) {
        const tinygltf::Value& specExt = extIt->second;
        readDoubleValue(specExt.Get("specularFactor"), specular->factor);
        readTextureInfo(specExt.Get("specularTexture"), specular->texture);
        readDoubleArray(specExt.Get("specularColorFactor"), specular->colorFactor, 3);
        readTextureInfo(specExt.Get("specularColorTexture"), specular->colorTexture);
        return true;
    }

    return false;
}

struct Iridescence
{
    double factor = 0.0;
    tinygltf::TextureInfo texture; // r channel
    double ior = 1.3;
    double thickness = 400.0;
    tinygltf::TextureInfo thicknessTexture; // g channel
};

bool
importIridescence(const tinygltf::ExtensionMap& extensions, Iridescence* iridescence)
{
    auto extIt = extensions.find("KHR_materials_iridescence");
    if (extIt != extensions.end()) {
        const tinygltf::Value& iridExt = extIt->second;
        readDoubleValue(iridExt.Get("iridescenceFactor"), iridescence->factor);
        readTextureInfo(iridExt.Get("iridescenceTexture"), iridescence->texture);
        readDoubleValue(iridExt.Get("iridescenceIor"), iridescence->ior);
        readDoubleValue(iridExt.Get("iridescenceThicknessMaximum"), iridescence->thickness);
        iridescence->thickness *= 0.001; // convert from nanometers to micrometers
        // TODO: we should handle the minimum thickness as well if we have a thickness texture.
        // OpenPBR doesn't support this though so the texture would have to be processed to
        // renormalize it.
        readTextureInfo(iridExt.Get("iridescenceThicknessTexture"), iridescence->thicknessTexture);
        return true;
    }

    return false;
}

struct DiffuseRoughness
{
    double factor = 1.0;
    tinygltf::TextureInfo texture; // r channel
};

bool
importDiffuseRoughness(const tinygltf::ExtensionMap& extensions, DiffuseRoughness* diffuseRoughness)
{
    auto extIt = extensions.find("KHR_materials_diffuse_roughness");
    if (extIt != extensions.end()) {
        const tinygltf::Value& drExt = extIt->second;
        readDoubleValue(drExt.Get("diffuseRoughnessFactor"), diffuseRoughness->factor);
        readTextureInfo(drExt.Get("diffuseRoughnessTexture"), diffuseRoughness->texture);
        return true;
    }

    return false;
}

struct Transmission
{
    double factor = 0.0;
    tinygltf::TextureInfo texture; // r channel
};

bool
importTransmission(const tinygltf::ExtensionMap& extensions, Transmission* transmission)
{
    if (auto extIt = extensions.find("KHR_materials_transmission"); extIt != extensions.end()) {
        const tinygltf::Value& transExt = extIt->second;
        readDoubleValue(transExt.Get("transmissionFactor"), transmission->factor);
        readTextureInfo(transExt.Get("transmissionTexture"), transmission->texture);
        return true;
    }

    return false;
}

struct Volume
{
    double thicknessFactor = 0.0;
    tinygltf::TextureInfo thicknessTexture; // g channel
    double attenuationDistance = std::numeric_limits<double>::infinity();
    double attenuationColor[3] = { 1.0, 1.0, 1.0 };
};

float
getOpenPbrTransmissionDepth(const Volume& volume)
{
    if (!std::isfinite(volume.attenuationDistance) ||
        (volume.attenuationColor[0] == 1.0 && volume.attenuationColor[1] == 1.0 &&
         volume.attenuationColor[2] == 1.0)) {
        return 0.0f;
    }
    return static_cast<float>(std::clamp(
      volume.attenuationDistance, 1.0e-6, static_cast<double>(std::numeric_limits<float>::max())));
}

bool
importVolume(const tinygltf::ExtensionMap& extensions, Volume* volume)
{
    if (auto extIt = extensions.find("KHR_materials_volume"); extIt != extensions.end()) {
        const tinygltf::Value& volumeExt = extIt->second;
        readDoubleValue(volumeExt.Get("thicknessFactor"), volume->thicknessFactor);
        if (volume->thicknessFactor == 0.0) {
            // If thickness factor is 0, we don't actually have a volume.
            return false;
        }
        readTextureInfo(volumeExt.Get("thicknessTexture"), volume->thicknessTexture);
        readDoubleValue(volumeExt.Get("attenuationDistance"), volume->attenuationDistance);
        readDoubleArray(volumeExt.Get("attenuationColor"), volume->attenuationColor, 3);
        return true;
    }

    return false;
}

// Adobe extension for supporting specular level for clearcoat (similar to specular extension)
struct AdobeClearcoatSpecular
{
    double ior = 1.5;
    double factor = 1.0;
    tinygltf::TextureInfo texture; // b channel
};

bool
importAdobeClearcoatSpecular(const tinygltf::ExtensionMap& extensions,
                             AdobeClearcoatSpecular* clearcoatSpecular,
                             const std::string& materialName)
{
    auto extIt = extensions.find("ADOBE_materials_clearcoat_specular");
    if (extIt != extensions.end()) {
        const tinygltf::Value& coatExt = extIt->second;
        double clearcoatIor = clearcoatSpecular->ior; // preserve default
        readDoubleValue(coatExt.Get("clearcoatIor"), clearcoatIor);
        // Per spec, IOR must be >= 1.0
        if (clearcoatIor >= 1.0) {
            clearcoatSpecular->ior = clearcoatIor;
        } else {
            TF_WARN("Material '%s': Skipping invalid IOR value %f in "
                    "ADOBE_materials_clearcoat_specular (must be >= 1.0)",
                    materialName.c_str(),
                    clearcoatIor);
        }
        readDoubleValue(coatExt.Get("clearcoatSpecularFactor"), clearcoatSpecular->factor);
        readTextureInfo(coatExt.Get("clearcoatSpecularTexture"), clearcoatSpecular->texture);
        return true;
    }

    return false;
}

// Extension for supporting colored tinting of clearcoat
struct AdobeClearcoatColor
{
    double factor[3] = { 1.0, 1.0, 1.0 };
    tinygltf::TextureInfo texture; // rgb channels
};

bool
importAdobeClearcoatColor(const tinygltf::ExtensionMap& extensions,
                          AdobeClearcoatColor* clearcoatColor)
{
    auto extIt = extensions.find("ADOBE_materials_clearcoat_tint");
    if (extIt != extensions.end()) {
        const tinygltf::Value& coatExt = extIt->second;
        readDoubleArray(coatExt.Get("clearcoatTintFactor"), clearcoatColor->factor, 3);
        readTextureInfo(coatExt.Get("clearcoatTintTexture"), clearcoatColor->texture);
        return true;
    }

    return false;
}

struct Dispersion
{
    double dispersion = 0.0;
};

bool
importDispersion(const tinygltf::ExtensionMap& extensions, Dispersion* dispersion)
{
    auto extIt = extensions.find("KHR_materials_dispersion");
    if (extIt != extensions.end()) {
        const tinygltf::Value& dispExt = extIt->second;
        readDoubleValue(dispExt.Get("dispersion"), dispersion->dispersion);
        return true;
    }

    return false;
}

// This is not a ratified extension yet!
// KHR_materials_diffuse_transmission
struct DiffuseTransmission
{
    double factor = 0.0;
    tinygltf::TextureInfo texture;      // a channel
    tinygltf::TextureInfo colorTexture; // rgb channels
    double colorFactor[3] = { 1.0, 1.0, 1.0 };
};

bool
importDiffuseTransmission(const tinygltf::ExtensionMap& extensions,
                          DiffuseTransmission* diffuseTransmission)
{
    auto extIt = extensions.find("KHR_materials_diffuse_transmission");
    if (extIt != extensions.end()) {
        const tinygltf::Value& dtExt = extIt->second;
        readDoubleValue(dtExt.Get("diffuseTransmissionFactor"), diffuseTransmission->factor);
        readTextureInfo(dtExt.Get("diffuseTransmissionTexture"), diffuseTransmission->texture);
        readTextureInfo(dtExt.Get("diffuseTransmissionColorTexture"),
                        diffuseTransmission->colorTexture);
        readDoubleArray(
          dtExt.Get("diffuseTransmissionColorFactor"), diffuseTransmission->colorFactor, 3);
        return true;
    }

    return false;
}

// This is not a ratified extension yet!
// KHR_materials_subsurface (AKA KHR_materials_sss)
struct Subsurface
{
    double scatterDistance = std::numeric_limits<double>::infinity();
    double scatterColor[3] = { 1.0, 1.0, 1.0 };
};

bool
importSubsurface(const tinygltf::ExtensionMap& extensions, Subsurface* subsurface)
{
    auto extIt = extensions.find("KHR_materials_subsurface");
    // KHR_materials_subsurface was known as KHR_materials_sss during development and there are a
    // few assets out there that use the old name. We should remove this fallback eventually
    if (extIt == extensions.end()) {
        extIt = extensions.find("KHR_materials_sss");
    }

    if (extIt != extensions.end()) {
        const tinygltf::Value& sssExt = extIt->second;
        readDoubleValue(sssExt.Get("scatterDistance"), subsurface->scatterDistance);
        readDoubleArray(sssExt.Get("scatterColor"), subsurface->scatterColor, 3);
        return true;
    }

    return false;
}

// This is not a ratified extension yet!
// KHR_materials_scatter
struct Scatter
{
    double scatterStrengthFactor = 0.0;
    tinygltf::TextureInfo scatterStrengthTexture; // a channel
    double scatterAnisotropy = 0.0; // ASM does not support scatter anisotropy but OpenPBR does
    double multiscatterColorFactor[3] = { 1.0, 1.0, 1.0 };
    tinygltf::TextureInfo multiscatterColorTexture; // rgb channels
};

bool
importScatter(const tinygltf::ExtensionMap& extensions, Scatter* scatter)
{
    auto extIt = extensions.find("KHR_materials_scatter");
    if (extIt != extensions.end()) {
        const tinygltf::Value& sssExt = extIt->second;
        readDoubleArray(sssExt.Get("multiscatterColorFactor"), scatter->multiscatterColorFactor, 3);
        readTextureInfo(sssExt.Get("multiscatterColorTexture"), scatter->multiscatterColorTexture);
        readDoubleValue(sssExt.Get("scatterAnisotropy"), scatter->scatterAnisotropy);
        readDoubleValue(sssExt.Get("scatterStrengthFactor"), scatter->scatterStrengthFactor);
        readTextureInfo(sssExt.Get("scatterStrengthTexture"), scatter->scatterStrengthTexture);
        return true;
    }

    return false;
}

// This is not a ratified extension yet!
// KHR_materials_volume_scatter
struct VolumeScatter
{
    double scatterAnisotropy = 0.0; // ASM does not support scatter anisotropy but OpenPBR does
    double multiscatterColorFactor[3] = { 0.0, 0.0, 0.0 };
    tinygltf::TextureInfo multiscatterColorTexture; // rgb channels
};

bool
importVolumeScatter(const tinygltf::ExtensionMap& extensions, VolumeScatter* volumeScatter)
{
    auto extIt = extensions.find("KHR_materials_volume_scatter");
    if (extIt != extensions.end()) {
        const tinygltf::Value& sssExt = extIt->second;
        if (!readDoubleArray(
              sssExt.Get("multiscatterColorFactor"), volumeScatter->multiscatterColorFactor, 3)) {
            // Some older exporters use "multiscatterColor"
            // instead of "multiscatterColorFactor"
            readDoubleArray(
              sssExt.Get("multiscatterColor"), volumeScatter->multiscatterColorFactor, 3);
        }
        readTextureInfo(sssExt.Get("multiscatterColorTexture"),
                        volumeScatter->multiscatterColorTexture);
        readDoubleValue(sssExt.Get("scatterAnisotropy"), volumeScatter->scatterAnisotropy);
        return true;
    }

    return false;
}

bool
importUnlit(const tinygltf::ExtensionMap& extensions)
{
    auto extIt = extensions.find("KHR_materials_unlit");
    return extIt != extensions.end();
}

void
convertVolumeScatterToASM(ImportGltfContext& ctx,
                          const VolumeScatter& volumeScatter,
                          const Volume& volume,
                          Material& outMaterial)
{
    GfVec3f multiscatterColorFactor(volumeScatter.multiscatterColorFactor[0],
                                    volumeScatter.multiscatterColorFactor[1],
                                    volumeScatter.multiscatterColorFactor[2]);
    importColorInput(ctx,
                     outMaterial.displayName,
                     "multiscatterColorTexture",
                     outMaterial.scatteringColor,
                     volumeScatter.multiscatterColorTexture,
                     volumeScatter.multiscatterColorFactor);

    GfVec3f singleScatteringAlbedo = multiscatterToSingleScatter(multiscatterColorFactor, 0.0f);

    GfVec3f attenuationColor =
      GfVec3f(volume.attenuationColor[0], volume.attenuationColor[1], volume.attenuationColor[2]);

    // Calculate the extinction coefficient from the attenuation color already in the volume
    // Now that we have the scattering extension, we know that this coefficient represents both
    // absorption and scattering. We will convert it to ASM using only ASM's scattering
    // properties.
    GfVec3f extinctionCoefficient(
      -std::max(std::log(attenuationColor[0]), 0.0f) / volume.attenuationDistance,
      -std::max(std::log(attenuationColor[1]), 0.0f) / volume.attenuationDistance,
      -std::max(std::log(attenuationColor[2]), 0.0f) / volume.attenuationDistance);

    // Calculate the extinction coefficient that would be considered to be from the scattering
    // part of ASM. This code is partly taken from the ASM implementation in Eclair (in
    // asm_volume_utils.h) It puts limits on the extinction coefficient to keep it in a
    // reasonable range and determines an appropriate extinction coefficient using the single
    // scattering albedo and scattering distance.
    float scatterDistance = std::fmaxf(1e-3f, volume.attenuationDistance);
    const float minExtinction = 1.0f / scatterDistance;
    GfVec3f extinctionFromScattering(minExtinction);
    const float maxAlbedo = std::fmaxf(
      singleScatteringAlbedo[0], std::fmaxf(singleScatteringAlbedo[1], singleScatteringAlbedo[2]));
    if (maxAlbedo > 0.0f) {
        // The max extinction can only be this many times bigger than the min extinction.
        constexpr float maxMultiplier = 1e3f;
        constexpr float inverseMaxMultiplier = 1.0f / maxMultiplier;
        GfVec3f multiplier = GfVec3f(maxAlbedo);
        GfVec3f multiplier2 = GfVec3f(maxAlbedo * inverseMaxMultiplier);
        multiplier2 = GfVec3f(std::fmaxf(singleScatteringAlbedo[0], multiplier2[0]),
                              std::fmaxf(singleScatteringAlbedo[1], multiplier2[1]),
                              std::fmaxf(singleScatteringAlbedo[2], multiplier2[2]));
        multiplier = GfCompDiv(multiplier, multiplier2);
        extinctionFromScattering = GfCompMult(extinctionFromScattering, multiplier);
    }
    // Once we have an extinction coeff from scattering, we can compare it to the real
    // extinction coeff and determine the scatter_distance_scale that we need to apply to
    // achieve the same amount of scattering and absorption.
    GfVec3f scatterDistanceScale = GfCompDiv(extinctionFromScattering, extinctionCoefficient);

    // If the scatter distance scale ended up being greater than 1, we need to scale the scatter
    // distance to compensate.
    float maxScatterDistance = std::fmaxf(
      scatterDistanceScale[0], std::fmaxf(scatterDistanceScale[1], scatterDistanceScale[2]));
    if (maxScatterDistance > 1.0f) {
        scatterDistance *= maxScatterDistance;
        scatterDistanceScale = GfCompDiv(scatterDistanceScale, GfVec3f(maxScatterDistance));
    }
    double scatterDistanceScaleArray[3] = { scatterDistanceScale[0],
                                            scatterDistanceScale[1],
                                            scatterDistanceScale[2] };
    importValue3(outMaterial.scatteringDistanceScale, scatterDistanceScaleArray);
    importValue1(outMaterial.scatteringDistance, scatterDistance);
    // If we've imported the volume scatter extension, the attenuation color
    // has been reinterpreted to include scattering and we need to erase the
    // previously calculated absorption color.
    double absorptionColor[3] = { 1.0, 1.0, 1.0 };
    importValue3(outMaterial.absorptionColor, absorptionColor);
    importValue1(outMaterial.absorptionDistance, 0.0);
}

void
convertAttenuationToOpenPBRSubsurface(const Volume& volume,
                                      float& subsurface_radius,
                                      GfVec3f& subsurface_radius_scale)
{
    if (getOpenPbrTransmissionDepth(volume) == 0.0f) {
        // Keep a non-absorbing volume optically unbounded without authoring infinity in USD.
        subsurface_radius = std::numeric_limits<float>::max();
        subsurface_radius_scale = GfVec3f(1.0f);
        return;
    }

    GfVec3f attenuationColor =
      GfVec3f(volume.attenuationColor[0], volume.attenuationColor[1], volume.attenuationColor[2]);

    // Calculate the extinction coefficient from the attenuation color already in the volume
    GfVec3f extinctionCoefficient(
      std::fmaxf(-std::log(attenuationColor[0]) / std::max(volume.attenuationDistance, 1e-6),
                 1e-6f),
      std::fmaxf(-std::log(attenuationColor[1]) / std::max(volume.attenuationDistance, 1e-6),
                 1e-6f),
      std::fmaxf(-std::log(attenuationColor[2]) / std::max(volume.attenuationDistance, 1e-6),
                 1e-6f));

    GfVec3f mfp = GfCompDiv(GfVec3f(1.0f), extinctionCoefficient);
    subsurface_radius = std::fmaxf(std::fmaxf(mfp[0], std::fmaxf(mfp[1], mfp[2])), 1e-6f);
    subsurface_radius_scale = GfCompDiv(mfp, GfVec3f(subsurface_radius));
}

void
convertScatterToOpenPBRSubsurfaceThinWalled(ImportGltfContext& ctx,
                                            const Scatter& scatter,
                                            OpenPbrMaterial& outMaterial)
{
    Input scatterStrength;
    importInput(ctx,
                outMaterial.displayName,
                "scatterStrength",
                scatterStrength,
                scatter.scatterStrengthTexture,
                AdobeTokens->a,
                &scatter.scatterStrengthFactor);
    if (scatterStrength.isEmpty()) {
        scatterStrength.value = 0.0f;
    }

    Input transmission = outMaterial.transmission_weight;
    if (transmission.isEmpty()) {
        transmission.value = 0.0f;
    }

    std::vector<ImageAsset> translatorImages = ctx.usd->images;
    InputTranslator inputTranslator(true, translatorImages, DEBUG_TAG);
    if (!inputTranslator.translateThinWalledScatterWeights("scatterWeights",
                                                           transmission,
                                                           scatterStrength,
                                                           outMaterial.transmission_weight,
                                                           outMaterial.subsurface_weight)) {
        TF_WARN("Failed to convert thin-walled scatter weights for material '%s'",
                outMaterial.displayName.c_str());
        return;
    }

    importColorInput(ctx,
                     outMaterial.displayName,
                     "multiscatterColor",
                     outMaterial.subsurface_color,
                     scatter.multiscatterColorTexture,
                     scatter.multiscatterColorFactor,
                     0.0f);
    if (outMaterial.subsurface_color.isEmpty()) {
        outMaterial.subsurface_color.value = GfVec3f(0.0f);
    }
    importValue1(outMaterial.subsurface_scatter_anisotropy, scatter.scatterAnisotropy);

    appendTranslatedImagesToUsdData(
      ctx, inputTranslator, { &outMaterial.transmission_weight, &outMaterial.subsurface_weight });
}

bool
convertScatterToOpenPBRTransmissionVolume(ImportGltfContext& ctx,
                                          const Scatter& scatter,
                                          const Volume& volume,
                                          OpenPbrMaterial& outMaterial)
{
    const float attenuationDistance = getOpenPbrTransmissionDepth(volume);
    if (attenuationDistance == 0.0f) {
        outMaterial.transmission_depth.value = 0.0f;
        outMaterial.transmission_scatter.value = GfVec3f(0.0f);
        return true;
    }

    Input multiscatterInput;
    importColorInput(ctx,
                     outMaterial.displayName,
                     "multiscatter",
                     multiscatterInput,
                     scatter.multiscatterColorTexture,
                     scatter.multiscatterColorFactor,
                     0.0f);
    if (multiscatterInput.isEmpty()) {
        multiscatterInput.value = GfVec3f(0.0f);
    }

    Input scatterStrength;
    importInput(ctx,
                outMaterial.displayName,
                "scatterStrength",
                scatterStrength,
                scatter.scatterStrengthTexture,
                AdobeTokens->a,
                &scatter.scatterStrengthFactor);

    if (scatterStrength.isEmpty()) {
        scatterStrength.value = 0.0f;
    }

    std::vector<ImageAsset> translatorImages = ctx.usd->images;
    InputTranslator inputTranslator(true, translatorImages, DEBUG_TAG);
    Input weightedMultiscatter;
    const Input black{ VtValue(GfVec3f(0.0f)) };
    if (!inputTranslator.translateLerp("weightedMultiscatter",
                                       black,
                                       multiscatterInput,
                                       scatterStrength,
                                       weightedMultiscatter,
                                       true,
                                       true)) {
        TF_WARN("Failed to apply scatter strength for material '%s'",
                outMaterial.displayName.c_str());
        return false;
    }

    Input singleScatterAlbedo;
    if (!inputTranslator.translateMultiscatterToSingleScatter("singleScatterAlbedo",
                                                              weightedMultiscatter,
                                                              scatter.scatterAnisotropy,
                                                              singleScatterAlbedo,
                                                              true)) {
        TF_WARN("Failed to convert multiscatter albedo for material '%s'",
                outMaterial.displayName.c_str());
        return false;
    }

    // When moving to OpenPBR 1.2, the following code can be removed.
    // OpenPBR 1.2 defines transmission_scatter as the single scatter albedo,
    // so we don't need to calculate the extinction times depth anymore.
    const GfVec3f attenuationColor(
      std::clamp(static_cast<float>(volume.attenuationColor[0]), 1.0e-6f, 1.0f),
      std::clamp(static_cast<float>(volume.attenuationColor[1]), 1.0e-6f, 1.0f),
      std::clamp(static_cast<float>(volume.attenuationColor[2]), 1.0e-6f, 1.0f));

    const GfVec3f extinctionTimesDepth(-std::log(attenuationColor[0]),
                                       -std::log(attenuationColor[1]),
                                       -std::log(attenuationColor[2]));
    Input extinctionTimesDepthInput;
    extinctionTimesDepthInput.value = extinctionTimesDepth;

    Input transmissionScatter;
    if (!inputTranslator.translateProduct("transmissionScatter",
                                          singleScatterAlbedo,
                                          extinctionTimesDepthInput,
                                          transmissionScatter,
                                          true,
                                          true)) {
        TF_WARN("Failed to scale transmission scatter for material '%s'",
                outMaterial.displayName.c_str());
        return false;
    }

    if (transmissionScatter.image >= 0) {
        auto [valid, image] = inputTranslator.getDecodedImage(transmissionScatter.image);
        if (!valid) {
            TF_WARN("Failed to decode transmission scatter for material '%s'",
                    outMaterial.displayName.c_str());
            return false;
        }
        // Quantizing the single-scatter representation to 8 bits loses substantial color
        // information near unit albedo. Keep the existing color encoding in a float texture.
        ImageAsset asset;
        asset.name = "transmissionScatter";
        asset.uri = "transmissionScatter-" + std::to_string(ctx.usd->images.size()) + ".exr";
        asset.format = ImageFormatExr;
        if (!image.write(asset)) {
            TF_WARN("Failed to encode transmission scatter for material '%s'",
                    outMaterial.displayName.c_str());
            return false;
        }
        auto& translatedImages = inputTranslator.getImages();
        transmissionScatter.image = static_cast<int>(translatedImages.size());
        translatedImages.push_back(std::move(asset));
    }

    appendTranslatedImagesToUsdData(ctx, inputTranslator, { &transmissionScatter });
    outMaterial.transmission_scatter = std::move(transmissionScatter);
    outMaterial.transmission_color.value = attenuationColor;
    outMaterial.transmission_depth.value = attenuationDistance;
    importValue1(outMaterial.transmission_scatter_anisotropy, scatter.scatterAnisotropy);
    return true;
}

// Convert the volume scatter properties to be used as subsurface slab in OpenPBR.
void
convertVolumeScatterToOpenPBRSubsurface(ImportGltfContext& ctx,
                                        const VolumeScatter& volumeScatter,
                                        const Volume& volume,
                                        OpenPbrMaterial& outMaterial)
{
    importColorInput(ctx,
                     outMaterial.displayName,
                     "multiscatterColorTexture",
                     outMaterial.subsurface_color,
                     volumeScatter.multiscatterColorTexture,
                     volumeScatter.multiscatterColorFactor);

    float subsurface_radius = 0.0f;
    GfVec3f subsurface_radius_scale(1.0f);
    convertAttenuationToOpenPBRSubsurface(volume, subsurface_radius, subsurface_radius_scale);
    double subsurface_radius_scale_array[3] = { subsurface_radius_scale[0],
                                                subsurface_radius_scale[1],
                                                subsurface_radius_scale[2] };
    importValue3(outMaterial.subsurface_radius_scale, subsurface_radius_scale_array);
    importValue1(outMaterial.subsurface_radius, subsurface_radius);
    importValue1(outMaterial.subsurface_scatter_anisotropy, volumeScatter.scatterAnisotropy);
}

// Legacy volume scattering uses the same OpenPBR representation as KHR_materials_scatter,
// with unit strength.
bool
convertVolumeScatterToOpenPBRTransmission(ImportGltfContext& ctx,
                                          const VolumeScatter& volumeScatter,
                                          const Volume& volume,
                                          OpenPbrMaterial& outMaterial)
{
    Scatter scatter;
    scatter.scatterStrengthFactor = 1.0;
    scatter.scatterAnisotropy = volumeScatter.scatterAnisotropy;
    scatter.multiscatterColorTexture = volumeScatter.multiscatterColorTexture;
    for (int c = 0; c < 3; ++c) {
        scatter.multiscatterColorFactor[c] = volumeScatter.multiscatterColorFactor[c];
    }
    return convertScatterToOpenPBRTransmissionVolume(ctx, scatter, volume, outMaterial);
}

// Returns the index of the material for primitives without a material, creating it on first use.
// The glTF spec defines it as an empty material: white, fully metallic and fully rough. It gets the
// values that an empty material imports as.
int
importDefaultMaterial(ImportGltfContext& ctx)
{
    if (ctx.defaultMaterial < 0) {
        if (isNativeOpenPbrProcessingEnabled()) {
            auto [index, m] = ctx.usd->addOpenPbrMaterial();
            m.displayName = "DefaultMaterial";
            m.base_color.value = GfVec3f(1.0f);
            m.base_metalness.value = 1.0f;
            m.specular_roughness.value = 1.0f;
            m.specular_ior.value = 1.5f;
            m.geometry_opacity.value = 1.0f;
            m.geometry_thin_walled.value = true;
            ctx.defaultMaterial = index;
        } else {
            auto [index, m] = ctx.usd->addMaterial();
            m.displayName = "DefaultMaterial";
            m.diffuseColor.value = GfVec3f(1.0f);
            m.metallic.value = 1.0f;
            m.roughness.value = 1.0f;
            m.opacity.value = 1.0f;
            ctx.defaultMaterial = index;
        }
    }
    return ctx.defaultMaterial;
}

bool
importMaterials(ImportGltfContext& ctx)
{
    // map used to track created textures converted from specular glossiness to avoid duplication
    std::unordered_map<std::string, int> specGlossTextureCache;

    // map used to track created textures converted from anisotropy to avoid duplication
    std::unordered_map<std::string, int> anisotropyTextureCache;

    const bool useOpenPbr = isNativeOpenPbrProcessingEnabled();

    if (useOpenPbr) {
        ctx.usd->openPbrMaterials.resize(ctx.gltf->materials.size());
    } else {
        ctx.usd->materials.resize(ctx.gltf->materials.size());
    }

    for (size_t i = 0; i < ctx.gltf->materials.size(); i++) {
        // gm = glTF material, m = USD material
        const tinygltf::Material& gm = ctx.gltf->materials[i];

        if (useOpenPbr) {
            OpenPbrMaterial& m = ctx.usd->openPbrMaterials[i];
            m.displayName = gm.name.empty() ? "Material" + std::to_string(i) : gm.name;

            // KHR_materials_pbrSpecularGlossiness data, in extensions, requires some cherrypicking.
            auto it = gm.extensions.find("KHR_materials_pbrSpecularGlossiness");
            if (it != gm.extensions.end()) {
                const tinygltf::Value& specGlossVal = it->second;
                const tinygltf::Value& diffuseFactorVal = specGlossVal.Get("diffuseFactor");
                const tinygltf::Value& specularFactorVal = specGlossVal.Get("specularFactor");
                const tinygltf::Value& glossinessFactorVal = specGlossVal.Get("glossinessFactor");
                const tinygltf::Value& diffuseTextureVal = specGlossVal.Get("diffuseTexture");
                const tinygltf::Value& specGlossTextureVal =
                  specGlossVal.Get("specularGlossinessTexture");
                double diffuseFactor[4] = { 1, 1, 1, 1 }; // default diffuseFactor values
                if (diffuseFactorVal.IsArray()) {
                    readDoubleArray(diffuseFactorVal, diffuseFactor, 4);
                }

                double specularFactor[3] = { 1, 1, 1 }; // default specularFactor values
                if (specularFactorVal.IsArray()) {
                    readDoubleArray(specularFactorVal, specularFactor, 3);
                }

                float glosinessFactor = 1.0; // default glossinessFactor
                if (glossinessFactorVal.IsNumber()) {
                    glosinessFactor = glossinessFactorVal.GetNumberAsDouble();
                }

                Input diffuseColor;
                Input specularColor;
                Input opacity;
                diffuseColor.value =
                  GfVec4f(diffuseFactor[0], diffuseFactor[1], diffuseFactor[2], diffuseFactor[3]);
                specularColor.value =
                  GfVec4f(specularFactor[0], specularFactor[1], specularFactor[2], glosinessFactor);

                tinygltf::TextureInfo diffuseTextureInfo;
                if (!readTextureInfo(diffuseTextureVal, diffuseTextureInfo))
                    diffuseTextureInfo.index = -1;
                if (diffuseTextureInfo.index >= 0) {
                    int imageIndex =
                      importImage(ctx, diffuseTextureInfo.index, m.displayName, "diffuse");
                    importTexture(ctx.gltf,
                                  imageIndex,
                                  diffuseTextureInfo.index,
                                  diffuseTextureInfo.texCoord,
                                  diffuseColor,
                                  AdobeTokens->rgb,
                                  AdobeTokens->sRGB);
                    importTextureTransform(diffuseTextureInfo.extensions, diffuseColor);

                    if (gm.alphaMode == "BLEND" || gm.alphaMode == "MASK") {
                        opacity = diffuseColor;
                        importTexture(ctx.gltf,
                                      imageIndex,
                                      diffuseTextureInfo.index,
                                      diffuseTextureInfo.texCoord,
                                      opacity,
                                      AdobeTokens->a,
                                      AdobeTokens->raw);
                        importScale1(opacity, diffuseFactor[3]);
                    }
                }

                tinygltf::TextureInfo specularTextureInfo;
                if (!readTextureInfo(specGlossTextureVal, specularTextureInfo))
                    specularTextureInfo.index = -1;
                if (specularTextureInfo.index >= 0) {
                    int imageIndex =
                      importImage(ctx, specularTextureInfo.index, m.displayName, "specGloss");
                    importTexture(ctx.gltf,
                                  imageIndex,
                                  specularTextureInfo.index,
                                  specularTextureInfo.texCoord,
                                  specularColor,
                                  AdobeTokens->rgb,
                                  AdobeTokens->sRGB);
                    importTextureTransform(specularTextureInfo.extensions, specularColor);
                }

                translateSpecularGlossinessToMetallicRoughness(ctx,
                                                               specGlossTextureCache,
                                                               diffuseColor,
                                                               specularColor,
                                                               opacity,
                                                               gm.alphaMode,
                                                               m.base_color,
                                                               m.geometry_opacity,
                                                               m.base_metalness,
                                                               m.specular_roughness);

            } else {
                // Import pbrMetallicRoughness.baseColorTexture from glTF
                int diffuseTexture = gm.pbrMetallicRoughness.baseColorTexture.index;
                int mrTexture = gm.pbrMetallicRoughness.metallicRoughnessTexture.index;
                const std::vector<double>& diffuse = gm.pbrMetallicRoughness.baseColorFactor;
                if (diffuseTexture >= 0) {
                    int imageIndex = importImage(ctx, diffuseTexture, m.displayName, "diffuse");
                    importTexture(ctx.gltf,
                                  imageIndex,
                                  diffuseTexture,
                                  gm.pbrMetallicRoughness.baseColorTexture.texCoord,
                                  m.base_color,
                                  AdobeTokens->rgb,
                                  AdobeTokens->sRGB);
                    importScale3(m.base_color, diffuse.data());
                    importTextureTransform(gm.pbrMetallicRoughness.baseColorTexture.extensions,
                                           m.base_color);
                    if (gm.alphaMode == "BLEND" || gm.alphaMode == "MASK") {
                        importTexture(ctx.gltf,
                                      imageIndex,
                                      diffuseTexture,
                                      gm.pbrMetallicRoughness.baseColorTexture.texCoord,
                                      m.geometry_opacity,
                                      AdobeTokens->a,
                                      AdobeTokens->raw);
                        importScale1(m.geometry_opacity, diffuse[3]);
                        m.geometry_opacity.uvRotation = m.base_color.uvRotation;
                        m.geometry_opacity.uvScale = m.base_color.uvScale;
                        m.geometry_opacity.uvTranslation = m.base_color.uvTranslation;
                    }
                } else if (diffuse.size()) {
                    importValue3(m.base_color, diffuse.data());
                    importValue1(m.geometry_opacity, diffuse[3]);
                }
                // Import pbrMetallicRoughness.metallicRoughnessTexture from glTF
                if (mrTexture >= 0) {
                    int imageIndex =
                      importImage(ctx, mrTexture, m.displayName, "metallicRoughness");
                    importTexture(ctx.gltf,
                                  imageIndex,
                                  mrTexture,
                                  gm.pbrMetallicRoughness.metallicRoughnessTexture.texCoord,
                                  m.specular_roughness,
                                  AdobeTokens->g,
                                  AdobeTokens->raw);
                    importTexture(ctx.gltf,
                                  imageIndex,
                                  mrTexture,
                                  gm.pbrMetallicRoughness.metallicRoughnessTexture.texCoord,
                                  m.base_metalness,
                                  AdobeTokens->b,
                                  AdobeTokens->raw);

                    importScale1(m.base_metalness, gm.pbrMetallicRoughness.metallicFactor);
                    importScale1(m.specular_roughness, gm.pbrMetallicRoughness.roughnessFactor);
                    importTextureTransform(
                      gm.pbrMetallicRoughness.metallicRoughnessTexture.extensions,
                      m.specular_roughness);
                    m.base_metalness.uvRotation = m.specular_roughness.uvRotation;
                    m.base_metalness.uvScale = m.specular_roughness.uvScale;
                    m.base_metalness.uvTranslation = m.specular_roughness.uvTranslation;
                } else {
                    importValue1(m.base_metalness, gm.pbrMetallicRoughness.metallicFactor);
                    importValue1(m.specular_roughness, gm.pbrMetallicRoughness.roughnessFactor);
                }

                double ior = 1.5;
                importIor(gm.extensions, &ior, m.displayName);
                importValue1(m.specular_ior, ior);

                DiffuseRoughness diffuseRoughness;
                if (importDiffuseRoughness(gm.extensions, &diffuseRoughness)) {
                    importInput(ctx,
                                m.displayName,
                                "diffuseRoughness",
                                m.base_diffuse_roughness,
                                diffuseRoughness.texture,
                                AdobeTokens->r,
                                &diffuseRoughness.factor);
                }

                Specular specular;
                if (importSpecular(gm.extensions, &specular)) {
                    importInput(ctx,
                                m.displayName,
                                "specularWeight",
                                m.specular_weight,
                                specular.texture,
                                AdobeTokens->a,
                                &specular.factor,
                                1.0);
                    importColorInput(ctx,
                                     m.displayName,
                                     "specularColor",
                                     m.specular_color,
                                     specular.colorTexture,
                                     specular.colorFactor,
                                     1.0);
                }

                Iridescence iridescence;
                if (importIridescence(gm.extensions, &iridescence)) {
                    importInput(ctx,
                                m.displayName,
                                "iridescence",
                                m.thin_film_weight,
                                iridescence.texture,
                                AdobeTokens->r,
                                &iridescence.factor);
                    importValue1(m.thin_film_ior, iridescence.ior);
                    importInput(ctx,
                                m.displayName,
                                "iridescenceThickness",
                                m.thin_film_thickness,
                                iridescence.thicknessTexture,
                                AdobeTokens->g,
                                &iridescence.thickness);
                }

                auto extIt = gm.extensions.find("KHR_materials_anisotropy");
                if (extIt != gm.extensions.end()) {
                    importAnisotropyDataOpenPBR(ctx, gm, extIt->second, m, anisotropyTextureCache);
                }

                Clearcoat clearcoat;
                Coat coat;
                if (importCoat(gm.extensions, &coat, m.displayName)) {
                    importInput(ctx,
                                m.displayName,
                                "coat",
                                m.coat_weight,
                                coat.texture,
                                AdobeTokens->r,
                                &coat.factor);
                    importInput(ctx,
                                m.displayName,
                                "coatRoughness",
                                m.coat_roughness,
                                coat.roughnessTexture,
                                AdobeTokens->g,
                                &coat.roughnessFactor);
                    importNormalInput(
                      ctx, m.displayName, "coatNormal", m.geometry_coat_normal, coat.normalTexture);
                    importValue1(m.coat_ior, coat.ior);
                    importColorInput(ctx,
                                     m.displayName,
                                     "coatColor",
                                     m.coat_color,
                                     coat.colorTexture,
                                     coat.colorFactor,
                                     1.0);
                    importValue1(m.coat_darkening, coat.darkeningFactor);
                    importInput(ctx,
                                m.displayName,
                                "coatRoughnessAnisotropy",
                                m.coat_roughness_anisotropy,
                                coat.anisotropyTexture,
                                AdobeTokens->b,
                                &coat.anisotropyStrength);
                } else if (importClearcoat(gm.extensions, &clearcoat)) {
                    importInput(ctx,
                                m.displayName,
                                "clearcoat",
                                m.coat_weight,
                                clearcoat.texture,
                                AdobeTokens->r,
                                &clearcoat.factor);
                    importInput(ctx,
                                m.displayName,
                                "clearcoatRoughness",
                                m.coat_roughness,
                                clearcoat.roughnessTexture,
                                AdobeTokens->g,
                                &clearcoat.roughnessFactor);
                    importNormalInput(ctx,
                                      m.displayName,
                                      "clearcoatNormal",
                                      m.geometry_coat_normal,
                                      clearcoat.normalTexture);

                    AdobeClearcoatSpecular clearcoatSpecular;
                    if (importAdobeClearcoatSpecular(
                          gm.extensions, &clearcoatSpecular, m.displayName)) {
                        importValue1(m.coat_ior, clearcoatSpecular.ior);
                        importInput(ctx,
                                    m.displayName,
                                    "clearcoatSpecular",
                                    m.coatSpecularLevel,
                                    clearcoatSpecular.texture,
                                    AdobeTokens->b,
                                    &clearcoatSpecular.factor,
                                    1.0);
                    }
                    AdobeClearcoatColor clearcoatColor;
                    if (importAdobeClearcoatColor(gm.extensions, &clearcoatColor)) {
                        importColorInput(ctx,
                                         m.displayName,
                                         "clearcoatColor",
                                         m.coat_color,
                                         clearcoatColor.texture,
                                         clearcoatColor.factor,
                                         1.0);
                    }
                }

                Fuzz fuzz;
                Sheen sheen;
                if (importFuzz(gm.extensions, &fuzz)) {
                    importInput(ctx,
                                m.displayName,
                                "fuzz",
                                m.fuzz_weight,
                                fuzz.texture,
                                AdobeTokens->r,
                                &fuzz.factor);
                    importColorInput(ctx,
                                     m.displayName,
                                     "fuzzColor",
                                     m.fuzz_color,
                                     fuzz.colorTexture,
                                     fuzz.colorFactor);
                    importInput(ctx,
                                m.displayName,
                                "fuzzRoughness",
                                m.fuzz_roughness,
                                fuzz.roughnessTexture,
                                AdobeTokens->a,
                                &fuzz.roughnessFactor,
                                -1.0); // Use -1.0 as default so 0.0 values are imported

                } else if (importSheen(gm.extensions, &sheen)) {
                    importColorInput(ctx,
                                     m.displayName,
                                     "sheenColor",
                                     m.fuzz_color,
                                     sheen.colorTexture,
                                     sheen.colorFactor);
                    importInput(ctx,
                                m.displayName,
                                "sheenRoughness",
                                m.fuzz_roughness,
                                sheen.roughnessTexture,
                                AdobeTokens->a,
                                &sheen.roughnessFactor);
                    m.fuzz_weight = Input{ VtValue(1.0f) };
                }

                bool thinWalled = true;
                Transmission transmission;
                bool hasTransmission = false;
                if (importTransmission(gm.extensions, &transmission)) {
                    importInput(ctx,
                                m.displayName,
                                "transmission",
                                m.transmission_weight,
                                transmission.texture,
                                AdobeTokens->r,
                                &transmission.factor);
                    hasTransmission = true;
                }

                // Note that it's okay if both transmission and diffuse transmission extensions are
                // present, since they are somewhat analogous to OpenPBR's transmission and
                // subsurface lobes. Their weights even blend the same way.
                DiffuseTransmission diffuseTransmission;
                bool hasSubsurface = false;
                // Temporary storage for diffuse transmission color imported from GLTF. This will
                // either be applied as subsurface_color in the thin-walled case, or as a coat layer
                // in a volume material. We don't know which case will be used until after all
                // extensions are processed.
                Input diffuse_transmission_color;
                if (importDiffuseTransmission(gm.extensions, &diffuseTransmission)) {
                    hasSubsurface = true;
                    importInput(ctx,
                                m.displayName,
                                "diffuseTransmission",
                                m.subsurface_weight,
                                diffuseTransmission.texture,
                                AdobeTokens->a,
                                &diffuseTransmission.factor);

                    // This diffuse transmission color is temporary and will either be applied as
                    // subsurface_color in the thin-walled case, or as a coat layer in a volume
                    // material. This happens at the end of the import process, once all extensions
                    // have been processed.
                    importColorInput(ctx,
                                     m.displayName,
                                     "diffuseTransmissionColor",
                                     diffuse_transmission_color,
                                     diffuseTransmission.colorTexture,
                                     diffuseTransmission.colorFactor,
                                     1.0f);
                }

                Volume volume;
                if (importVolume(gm.extensions, &volume)) {
                    if (hasTransmission || hasSubsurface) {
                        thinWalled = false;
                        importInput(ctx,
                                    m.displayName,
                                    "thickness",
                                    m.volumeThickness,
                                    volume.thicknessTexture,
                                    AdobeTokens->g,
                                    &volume.thicknessFactor);
                    }
                    if (hasTransmission) {
                        importValue1(m.transmission_depth, getOpenPbrTransmissionDepth(volume));
                        importValue3(m.transmission_color, volume.attenuationColor);
                    }
                    if (hasSubsurface) {
                        float subsurface_radius = 0.0f;
                        GfVec3f subsurface_radius_scale(1.0f);
                        convertAttenuationToOpenPBRSubsurface(
                          volume, subsurface_radius, subsurface_radius_scale);
                        importValue1(m.subsurface_radius, subsurface_radius);
                        double subsurface_radius_scale_array[3] = { subsurface_radius_scale[0],
                                                                    subsurface_radius_scale[1],
                                                                    subsurface_radius_scale[2] };
                        importValue3(m.subsurface_radius_scale, subsurface_radius_scale_array);
                        double no_scatter[3] = { 0.0, 0.0, 0.0 };
                        importValue3(m.subsurface_color, no_scatter);
                    }
                }

                Scatter scatter;
                // If KHR_materials_scatter doesn't exist, look for legacy scatter extensions,
                // which are only defined on volumetric materials.
                if (importScatter(gm.extensions, &scatter)) {
                    if (thinWalled) {
                        convertScatterToOpenPBRSubsurfaceThinWalled(ctx, scatter, m);
                        hasSubsurface = true;
                    } else {
                        if (!convertScatterToOpenPBRTransmissionVolume(ctx, scatter, volume, m)) {
                            return false;
                        }
                    }
                } else if (!thinWalled) {
                    VolumeScatter volumeScatter;
                    if (importVolumeScatter(gm.extensions, &volumeScatter)) {
                        if (hasSubsurface) {
                            convertVolumeScatterToOpenPBRSubsurface(ctx, volumeScatter, volume, m);
                        }
                        if (hasTransmission) {
                            if (!convertVolumeScatterToOpenPBRTransmission(
                                  ctx, volumeScatter, volume, m)) {
                                return false;
                            }
                        }
                    } else {
                        Subsurface subsurface;
                        if (importSubsurface(gm.extensions, &subsurface)) {
                            importValue1(m.subsurface_radius, subsurface.scatterDistance);
                            importValue3(m.subsurface_color, subsurface.scatterColor);
                            m.subsurface_weight = Input{ VtValue(1.0f) };
                        }
                    }
                }

                Dispersion dispersion;
                if (importDispersion(gm.extensions, &dispersion)) {
                    importValue1(m.transmission_dispersion_abbe_number, 20.0f);
                    importValue1(m.transmission_dispersion_scale, dispersion.dispersion);
                }

                m.geometry_thin_walled.value = VtValue(thinWalled);
                handleSurfaceGltfSurfaceTintingForOpenPBR(
                  ctx, m, diffuse_transmission_color, hasTransmission, hasSubsurface);
            }
            bool unlit = importUnlit(gm.extensions);
            double emissiveStrength = 1.0;
            importEmissionStrength(gm.extensions, &emissiveStrength);
            if (gm.emissiveTexture.index >= 0) {
                int imageIndex =
                  importImage(ctx, gm.emissiveTexture.index, m.displayName, "emissive");
                importTexture(ctx.gltf,
                              imageIndex,
                              gm.emissiveTexture.index,
                              gm.emissiveTexture.texCoord,
                              m.emission_color,
                              AdobeTokens->rgb,
                              AdobeTokens->sRGB);
                importScale3(m.emission_color, gm.emissiveFactor.data(), emissiveStrength);
                importTextureTransform(gm.emissiveTexture.extensions, m.emission_color);
                m.emission_luminance = Input{ VtValue(1000.0f) };
            } else if (gm.emissiveFactor.size() == 3 &&
                       (gm.emissiveFactor[0] > 0 || gm.emissiveFactor[1] > 0 ||
                        gm.emissiveFactor[2] > 0)) {
                importValue3(m.emission_color, gm.emissiveFactor.data(), emissiveStrength);
                m.emission_luminance = Input{ VtValue(1000.0f) };
            } else if (unlit) {
                m.emission_color = m.base_color;
                std::array<double, 3> black = { 0, 0, 0 };
                importValue3(m.base_color, black.data());
                m.isUnlit = true;
            }
            if (gm.alphaMode == "MASK") {
                m.opacityThreshold = static_cast<float>(gm.alphaCutoff);
            }

            // Import normal map
            // Normal maps should not get the sRGB treatment and hence should be read as "raw"
            // 8-bit channel data
            if (gm.normalTexture.index >= 0) {
                int imageIndex = importImage(ctx, gm.normalTexture.index, m.displayName, "normal");
                importTexture(ctx.gltf,
                              imageIndex,
                              gm.normalTexture.index,
                              gm.normalTexture.texCoord,
                              m.geometry_normal,
                              AdobeTokens->rgb,
                              AdobeTokens->raw);
                importTextureTransform(gm.normalTexture.extensions, m.geometry_normal);
                // normal.scale for 8-bit normal maps is 2,2,2,1 and normal.bias is -1,-1,-1, 0
                // We then incorporate the scale from the glTF normalTexture into the
                // normal.scale and normal.bias. The official usdchecker will flag scale and bias
                // that are not 2 and -1 for normal map texture readers:
                // https://github.com/PixarAnimationStudios/USD/blob/release/pxr/usd/usdUtils/complianceChecker.py#L568
                float xyScale = 2.0f * gm.normalTexture.scale;
                float xyBias = -1.0f * gm.normalTexture.scale;
                m.geometry_normal.scale = GfVec4f(xyScale, xyScale, 2.0f, 1.0f);
                m.geometry_normal.bias = GfVec4f(xyBias, xyBias, -1.0f, 0.0f);
                m.normalScale = gm.normalTexture.scale;
            }
            if (gm.occlusionTexture.index >= 0) {
                int imageIndex =
                  importImage(ctx, gm.occlusionTexture.index, m.displayName, "occlusion");
                importTexture(ctx.gltf,
                              imageIndex,
                              gm.occlusionTexture.index,
                              gm.occlusionTexture.texCoord,
                              m.occlusion,
                              AdobeTokens->r,
                              AdobeTokens->raw);
                importScale1(m.occlusion, gm.occlusionTexture.strength);
                importTextureTransform(gm.occlusionTexture.extensions, m.occlusion);
            } else if (gm.occlusionTexture.strength != 1.0) {
                importValue1(m.occlusion, gm.occlusionTexture.strength);
            }
            if (m.clearcoatModelsTransmissionTint) {
                m.geometry_coat_normal = m.geometry_normal;
                m.geometry_coat_tangent = m.geometry_tangent;
            }
        } else {
            Material& m = ctx.usd->materials[i];
            m.displayName = gm.name.empty() ? "Material" + std::to_string(i) : gm.name;

            auto it = gm.extensions.find("KHR_materials_pbrSpecularGlossiness");
            if (it != gm.extensions.end()) {
                const tinygltf::Value& specGlossVal = it->second;
                const tinygltf::Value& diffuseFactorVal = specGlossVal.Get("diffuseFactor");
                const tinygltf::Value& specularFactorVal = specGlossVal.Get("specularFactor");
                const tinygltf::Value& glossinessFactorVal = specGlossVal.Get("glossinessFactor");
                const tinygltf::Value& diffuseTextureVal = specGlossVal.Get("diffuseTexture");
                const tinygltf::Value& specGlossTextureVal =
                  specGlossVal.Get("specularGlossinessTexture");
                double diffuseFactor[4] = { 1, 1, 1, 1 };
                if (diffuseFactorVal.IsArray()) {
                    readDoubleArray(diffuseFactorVal, diffuseFactor, 4);
                }
                double specularFactor[3] = { 1, 1, 1 };
                if (specularFactorVal.IsArray()) {
                    readDoubleArray(specularFactorVal, specularFactor, 3);
                }
                float glosinessFactor = 1.0;
                if (glossinessFactorVal.IsNumber()) {
                    glosinessFactor = glossinessFactorVal.GetNumberAsDouble();
                }
                Input diffuseColor;
                Input specularColor;
                Input opacity;
                diffuseColor.value =
                  GfVec4f(diffuseFactor[0], diffuseFactor[1], diffuseFactor[2], diffuseFactor[3]);
                specularColor.value =
                  GfVec4f(specularFactor[0], specularFactor[1], specularFactor[2], glosinessFactor);
                tinygltf::TextureInfo diffuseTextureInfo;
                if (!readTextureInfo(diffuseTextureVal, diffuseTextureInfo))
                    diffuseTextureInfo.index = -1;
                if (diffuseTextureInfo.index >= 0) {
                    int imageIndex =
                      importImage(ctx, diffuseTextureInfo.index, m.displayName, "diffuse");
                    importTexture(ctx.gltf,
                                  imageIndex,
                                  diffuseTextureInfo.index,
                                  diffuseTextureInfo.texCoord,
                                  diffuseColor,
                                  AdobeTokens->rgb,
                                  AdobeTokens->sRGB);
                    importTextureTransform(diffuseTextureInfo.extensions, diffuseColor);
                    if (gm.alphaMode == "BLEND" || gm.alphaMode == "MASK") {
                        opacity = diffuseColor;
                        importTexture(ctx.gltf,
                                      imageIndex,
                                      diffuseTextureInfo.index,
                                      diffuseTextureInfo.texCoord,
                                      opacity,
                                      AdobeTokens->a,
                                      AdobeTokens->raw);
                        importScale1(opacity, diffuseFactor[3]);
                    }
                }
                tinygltf::TextureInfo specularTextureInfo;
                if (!readTextureInfo(specGlossTextureVal, specularTextureInfo))
                    specularTextureInfo.index = -1;
                if (specularTextureInfo.index >= 0) {
                    int imageIndex =
                      importImage(ctx, specularTextureInfo.index, m.displayName, "specGloss");
                    importTexture(ctx.gltf,
                                  imageIndex,
                                  specularTextureInfo.index,
                                  specularTextureInfo.texCoord,
                                  specularColor,
                                  AdobeTokens->rgb,
                                  AdobeTokens->sRGB);
                    importTextureTransform(specularTextureInfo.extensions, specularColor);
                }
                translateSpecularGlossinessToMetallicRoughness(ctx,
                                                               specGlossTextureCache,
                                                               diffuseColor,
                                                               specularColor,
                                                               opacity,
                                                               gm.alphaMode,
                                                               m.diffuseColor,
                                                               m.opacity,
                                                               m.metallic,
                                                               m.roughness);
            } else {
                // Import pbrMetallicRoughness.baseColorTexture from glTF
                int diffuseTexture = gm.pbrMetallicRoughness.baseColorTexture.index;
                int mrTexture = gm.pbrMetallicRoughness.metallicRoughnessTexture.index;
                const std::vector<double>& diffuse = gm.pbrMetallicRoughness.baseColorFactor;
                if (diffuseTexture >= 0) {
                    int imageIndex = importImage(ctx, diffuseTexture, m.displayName, "diffuse");
                    importTexture(ctx.gltf,
                                  imageIndex,
                                  diffuseTexture,
                                  gm.pbrMetallicRoughness.baseColorTexture.texCoord,
                                  m.diffuseColor,
                                  AdobeTokens->rgb,
                                  AdobeTokens->sRGB);
                    importScale3(m.diffuseColor, diffuse.data());
                    importTextureTransform(gm.pbrMetallicRoughness.baseColorTexture.extensions,
                                           m.diffuseColor);
                    if (gm.alphaMode == "BLEND" || gm.alphaMode == "MASK") {
                        importTexture(ctx.gltf,
                                      imageIndex,
                                      diffuseTexture,
                                      gm.pbrMetallicRoughness.baseColorTexture.texCoord,
                                      m.opacity,
                                      AdobeTokens->a,
                                      AdobeTokens->raw);
                        importScale1(m.opacity, diffuse[3]);
                        m.opacity.uvRotation = m.diffuseColor.uvRotation;
                        m.opacity.uvScale = m.diffuseColor.uvScale;
                        m.opacity.uvTranslation = m.diffuseColor.uvTranslation;
                    }
                } else if (diffuse.size()) {
                    importValue3(m.diffuseColor, diffuse.data());
                    importValue1(m.opacity, diffuse[3]);
                }
                // Import pbrMetallicRoughness.metallicRoughnessTexture from glTF
                if (mrTexture >= 0) {
                    int imageIndex =
                      importImage(ctx, mrTexture, m.displayName, "metallicRoughness");
                    importTexture(ctx.gltf,
                                  imageIndex,
                                  mrTexture,
                                  gm.pbrMetallicRoughness.metallicRoughnessTexture.texCoord,
                                  m.roughness,
                                  AdobeTokens->g,
                                  AdobeTokens->raw);
                    importTexture(ctx.gltf,
                                  imageIndex,
                                  mrTexture,
                                  gm.pbrMetallicRoughness.metallicRoughnessTexture.texCoord,
                                  m.metallic,
                                  AdobeTokens->b,
                                  AdobeTokens->raw);
                    importScale1(m.metallic, gm.pbrMetallicRoughness.metallicFactor);
                    importScale1(m.roughness, gm.pbrMetallicRoughness.roughnessFactor);
                    importTextureTransform(
                      gm.pbrMetallicRoughness.metallicRoughnessTexture.extensions, m.roughness);
                    m.metallic.uvRotation = m.roughness.uvRotation;
                    m.metallic.uvScale = m.roughness.uvScale;
                    m.metallic.uvTranslation = m.roughness.uvTranslation;
                } else {
                    importValue1(m.metallic, gm.pbrMetallicRoughness.metallicFactor);
                    importValue1(m.roughness, gm.pbrMetallicRoughness.roughnessFactor);
                }
                double ior = 1.5;
                if (importIor(gm.extensions, &ior, m.displayName)) {
                    importValue1(m.ior, ior);
                }
                Specular specular;
                if (importSpecular(gm.extensions, &specular)) {
                    importInput(ctx,
                                m.displayName,
                                "specularLevel",
                                m.specularLevel,
                                specular.texture,
                                AdobeTokens->a,
                                &specular.factor,
                                1.0);
                    importColorInput(ctx,
                                     m.displayName,
                                     "specularColor",
                                     m.specularColor,
                                     specular.colorTexture,
                                     specular.colorFactor,
                                     1.0);
                }
                auto extIt = gm.extensions.find("KHR_materials_anisotropy");
                if (extIt != gm.extensions.end()) {
                    AnisotropyData anisotropyData;
                    Image anisotropySrcImage;
                    float roughness = 0.0f;
                    if (m.roughness.value.IsHolding<float>()) {
                        roughness = m.roughness.value.UncheckedGet<float>();
                    }
                    if (importAnisotropyData(ctx,
                                             gm.extensions,
                                             extIt->second,
                                             m,
                                             roughness,
                                             anisotropyData,
                                             anisotropySrcImage)) {
                        importAnisotropyTexture(ctx,
                                                gm,
                                                m,
                                                roughness,
                                                anisotropyData,
                                                anisotropySrcImage,
                                                anisotropyTextureCache);
                    }
                }
                Clearcoat clearcoat;
                Coat coat;
                if (importCoat(gm.extensions, &coat, m.displayName)) {
                    importInput(ctx,
                                m.displayName,
                                "coat",
                                m.clearcoat,
                                coat.texture,
                                AdobeTokens->r,
                                &coat.factor);
                    importInput(ctx,
                                m.displayName,
                                "coatRoughness",
                                m.clearcoatRoughness,
                                coat.roughnessTexture,
                                AdobeTokens->g,
                                &coat.roughnessFactor);
                    importNormalInput(
                      ctx, m.displayName, "coatNormal", m.clearcoatNormal, coat.normalTexture);
                    importValue1(m.clearcoatIor, coat.ior);
                    importColorInput(ctx,
                                     m.displayName,
                                     "coatColor",
                                     m.clearcoatColor,
                                     coat.colorTexture,
                                     coat.colorFactor,
                                     1.0);
                } else if (importClearcoat(gm.extensions, &clearcoat)) {
                    importInput(ctx,
                                m.displayName,
                                "clearcoat",
                                m.clearcoat,
                                clearcoat.texture,
                                AdobeTokens->r,
                                &clearcoat.factor);
                    importInput(ctx,
                                m.displayName,
                                "clearcoatRoughness",
                                m.clearcoatRoughness,
                                clearcoat.roughnessTexture,
                                AdobeTokens->g,
                                &clearcoat.roughnessFactor);
                    importNormalInput(ctx,
                                      m.displayName,
                                      "clearcoatNormal",
                                      m.clearcoatNormal,
                                      clearcoat.normalTexture);
                    AdobeClearcoatSpecular clearcoatSpecular;
                    if (importAdobeClearcoatSpecular(
                          gm.extensions, &clearcoatSpecular, m.displayName)) {
                        importValue1(m.clearcoatIor, clearcoatSpecular.ior);
                        importInput(ctx,
                                    m.displayName,
                                    "clearcoatSpecular",
                                    m.clearcoatSpecular,
                                    clearcoatSpecular.texture,
                                    AdobeTokens->b,
                                    &clearcoatSpecular.factor,
                                    1.0);
                    }
                    AdobeClearcoatColor clearcoatColor;
                    if (importAdobeClearcoatColor(gm.extensions, &clearcoatColor)) {
                        importColorInput(ctx,
                                         m.displayName,
                                         "clearcoatColor",
                                         m.clearcoatColor,
                                         clearcoatColor.texture,
                                         clearcoatColor.factor,
                                         1.0);
                    }
                }
                Sheen sheen;
                if (importSheen(gm.extensions, &sheen)) {
                    importColorInput(ctx,
                                     m.displayName,
                                     "sheenColor",
                                     m.sheenColor,
                                     sheen.colorTexture,
                                     sheen.colorFactor);
                    importInput(ctx,
                                m.displayName,
                                "sheenRoughness",
                                m.sheenRoughness,
                                sheen.roughnessTexture,
                                AdobeTokens->a,
                                &sheen.roughnessFactor);
                }
                Transmission transmission;
                bool hasTransmission = false;
                if (importTransmission(gm.extensions, &transmission)) {
                    importInput(ctx,
                                m.displayName,
                                "transmission",
                                m.transmission,
                                transmission.texture,
                                AdobeTokens->r,
                                &transmission.factor);
                    hasTransmission = true;
                    // Note, the GLTF material model uses the baseColor to tint transmission
                    // through a surface. To emulate that behavior with ASM 4.0 we try to map
                    // the baseColor to the clearcoatColor and activate the clearcoat. This
                    // becomes complicated if the clearcoat is already in use. We try our best
                    // below, but we're not trying to blend signals to make this work at all cost
                    if (isInputUsed(m.diffuseColor)) {
                        if (!isInputUsed(m.clearcoat)) {
                            // Use the transmission strength as the strength for the lobe
                            m.clearcoat = m.transmission;
                            // Transfer the values from the regular specular lobe
                            m.clearcoatRoughness = m.roughness;
                            m.clearcoatNormal = m.normal;
                            m.clearcoatSpecular = m.specularLevel;
                            m.clearcoatIor = m.ior;
                            if (!isInputUsed(m.clearcoatColor)) {
                                m.clearcoatColor = m.diffuseColor;
                                // Mark that material as having a specific purpose for the
                                // clearcoat that was not authored in the source asset
                                m.clearcoatModelsTransmissionTint = true;
                            } else {
                                TF_WARN(
                                  "Can't map baseColor to clearcoatColor for transmission, since "
                                  "clearcoatColor is in use, for material %s",
                                  m.displayName.c_str());
                            }
                        } else {
                            TF_DEBUG_MSG(FILE_FORMAT_GLTF,
                                         "Can't touch clearcoat lobe to enable "
                                         "transmission tinting on material %s\n",
                                         m.displayName.c_str());
                        }
                    }
                }
                DiffuseTransmission diffuseTransmission;
                if (importDiffuseTransmission(gm.extensions, &diffuseTransmission)) {
                    // Note, the ASM 4.0 model does not have a diffuse transmission lobe, so
                    // we're approximating this effect by mapping it to general micro-facet
                    // transmission and volume absorption. Ideally we would make the micro-facet
                    // roughness very high to approach a diffuse transmission, but this would
                    // mess with general specular, so we're not changing roughness.
                    if (!hasTransmission) {
                        importInput(ctx,
                                    m.displayName,
                                    "transmission",
                                    m.transmission,
                                    diffuseTransmission.texture,
                                    AdobeTokens->a,
                                    &diffuseTransmission.factor);
                        importColorInput(ctx,
                                         m.displayName,
                                         "absorptionColor",
                                         m.absorptionColor,
                                         diffuseTransmission.colorTexture,
                                         diffuseTransmission.colorFactor);
                    } else {
                        TF_WARN("Material %s has both KHR_materials_transmission and "
                                "KHR_materials_diffuse_transmission. Ignoring the latter.",
                                m.displayName.c_str());
                    }
                }
                Volume volume;
                if (importVolume(gm.extensions, &volume) && volume.thicknessFactor > 0.0) {
                    // Note, the GLTF standard specifies a default of infinity, but ASM works better
                    // with 0
                    if (!std::isfinite(volume.attenuationDistance)) {
                        volume.attenuationDistance = 0.0;
                    }
                    volume.attenuationDistance =
                      std::min(volume.attenuationDistance,
                               static_cast<double>(std::numeric_limits<float>::max()));
                    importInput(ctx,
                                m.displayName,
                                "thickness",
                                m.volumeThickness,
                                volume.thicknessTexture,
                                AdobeTokens->g,
                                &volume.thicknessFactor);
                    importValue1(m.absorptionDistance, volume.attenuationDistance);
                    // absorptionColor from the extension is a constant and we use it as a
                    // multiplier on the existing absorptionColor, which is often the same as
                    // diffuse
                    GfVec3f mult(volume.attenuationColor[0],
                                 volume.attenuationColor[1],
                                 volume.attenuationColor[2]);
                    applyInputMultiplier(m.absorptionColor, mult);

                    // We only import volume scatter if we have volume already.
                    VolumeScatter volumeScatter;
                    if (importVolumeScatter(gm.extensions, &volumeScatter)) {
                        convertVolumeScatterToASM(ctx, volumeScatter, volume, m);

                    } else {
                        // Check for old, subsurface extension.
                        Subsurface subsurface;
                        if (importSubsurface(gm.extensions, &subsurface)) {
                            importValue1(m.scatteringDistance, subsurface.scatterDistance);
                            importValue3(m.scatteringColor, subsurface.scatterColor);
                        }
                    }
                }
            }
            bool unlit = importUnlit(gm.extensions);
            double emissiveStrength = 1.0;
            importEmissionStrength(gm.extensions, &emissiveStrength);
            if (gm.emissiveTexture.index >= 0) {
                int imageIndex =
                  importImage(ctx, gm.emissiveTexture.index, m.displayName, "emissive");
                importTexture(ctx.gltf,
                              imageIndex,
                              gm.emissiveTexture.index,
                              gm.emissiveTexture.texCoord,
                              m.emissiveColor,
                              AdobeTokens->rgb,
                              AdobeTokens->sRGB);
                importScale3(m.emissiveColor, gm.emissiveFactor.data(), emissiveStrength);
                importTextureTransform(gm.emissiveTexture.extensions, m.emissiveColor);
            } else if (gm.emissiveFactor.size() == 3 &&
                       (gm.emissiveFactor[0] > 0 || gm.emissiveFactor[1] > 0 ||
                        gm.emissiveFactor[2] > 0)) {
                importValue3(m.emissiveColor, gm.emissiveFactor.data(), emissiveStrength);
            } else if (unlit) {
                m.emissiveColor = m.diffuseColor;
                std::array<double, 3> black = { 0, 0, 0 };
                importValue3(m.diffuseColor, black.data());
                m.isUnlit = true;
            }
            if (gm.alphaMode == "MASK") {
                importValue1(m.opacityThreshold, gm.alphaCutoff);
            }
            // Import normal map
            // Normal maps should not get the sRGB treatment and hence should be read as "raw"
            // 8-bit channel data
            if (gm.normalTexture.index >= 0) {
                int imageIndex = importImage(ctx, gm.normalTexture.index, m.displayName, "normal");
                importTexture(ctx.gltf,
                              imageIndex,
                              gm.normalTexture.index,
                              gm.normalTexture.texCoord,
                              m.normal,
                              AdobeTokens->rgb,
                              AdobeTokens->raw);
                importTextureTransform(gm.normalTexture.extensions, m.normal);
                // normal.scale for 8-bit normal maps is 2,2,2,1 and normal.bias is -1,-1,-1, 0
                // We then incorporate the scale from the glTF normalTexture into the
                // normal.scale and normal.bias. The official usdchecker will flag scale and bias
                // that are not 2 and -1 for normal map texture readers:
                // https://github.com/PixarAnimationStudios/USD/blob/release/pxr/usd/usdUtils/complianceChecker.py#L568
                float xyScale = 2.0f * gm.normalTexture.scale;
                float xyBias = -1.0f * gm.normalTexture.scale;
                m.normal.scale = GfVec4f(xyScale, xyScale, 2.0f, 1.0f);
                m.normal.bias = GfVec4f(xyBias, xyBias, -1.0f, 0.0f);
                importValue1(m.normalScale, gm.normalTexture.scale);
            }
            if (gm.occlusionTexture.index >= 0) {
                int imageIndex =
                  importImage(ctx, gm.occlusionTexture.index, m.displayName, "occlusion");
                importTexture(ctx.gltf,
                              imageIndex,
                              gm.occlusionTexture.index,
                              gm.occlusionTexture.texCoord,
                              m.occlusion,
                              AdobeTokens->r,
                              AdobeTokens->raw);
                importScale1(m.occlusion, gm.occlusionTexture.strength);
                importTextureTransform(gm.occlusionTexture.extensions, m.occlusion);
            } else if (gm.occlusionTexture.strength != 1.0) {
                importValue1(m.occlusion, gm.occlusionTexture.strength);
            }
        }
    }
    return true;
}

void
importMeshJointWeights(const tinygltf::Model& model,
                       const tinygltf::Primitive& primitive,
                       Mesh& mesh)
{
    constexpr int MaxJointWeightSets = 8;
    static const std::vector<std::string> jointIndexKeys({ "JOINTS_0",
                                                           "JOINTS_1",
                                                           "JOINTS_2",
                                                           "JOINTS_3",
                                                           "JOINTS_4",
                                                           "JOINTS_5",
                                                           "JOINTS_6",
                                                           "JOINTS_7" });
    static const std::vector<std::string> jointWeightKeys({ "WEIGHTS_0",
                                                            "WEIGHTS_1",
                                                            "WEIGHTS_2",
                                                            "WEIGHTS_3",
                                                            "WEIGHTS_4",
                                                            "WEIGHTS_5",
                                                            "WEIGHTS_6",
                                                            "WEIGHTS_7" });

    int jointsIndices[MaxJointWeightSets];
    int weightsIndices[MaxJointWeightSets];
    jointsIndices[0] = getPrimitiveAttribute(primitive, jointIndexKeys[0]);
    weightsIndices[0] = getPrimitiveAttribute(primitive, jointWeightKeys[0]);

    // fast exit if there are no joints or weights.
    if (jointsIndices[0] == -1 && weightsIndices[0] == -1) {
        return;
    }

    int numJointSets = 1;
    for (int i = 1; i < MaxJointWeightSets; ++i) {
        jointsIndices[i] = getPrimitiveAttribute(primitive, jointIndexKeys[i]);
        weightsIndices[i] = getPrimitiveAttribute(primitive, jointWeightKeys[i]);
        if (jointsIndices[i] == -1)
            break;
        ++numJointSets;
    }

    // Use size_t for the element counts: getAccessorElementCount returns size_t and these values
    // drive array sizing below. Narrowing to int could turn a large count negative and produce a
    // huge size_t on resize (a negative-size allocation).
    size_t jointCounts[MaxJointWeightSets];
    size_t weightCounts[MaxJointWeightSets];
    for (int i = 0; i < numJointSets; ++i) {
        jointCounts[i] = getAccessorElementCount(model, jointsIndices[i]);
        weightCounts[i] = getAccessorElementCount(model, weightsIndices[i]);
    }

    // If there is no data, return
    if (jointCounts[0] == 0)
        return;

    // Validate accessor types for joints and weights to prevent buffer overflow attacks
    for (int i = 0; i < numJointSets; ++i) {
        if (jointsIndices[i] >= 0) {
            if (jointsIndices[i] >= static_cast<int>(model.accessors.size())) {
                TF_WARN("Joint accessor index %d out of bounds (length %zu) for mesh '%s'",
                        jointsIndices[i],
                        model.accessors.size(),
                        mesh.displayName.c_str());
                return;
            }
            const tinygltf::Accessor& jointAccessor = model.accessors[jointsIndices[i]];
            if (jointAccessor.type != TINYGLTF_TYPE_VEC4) {
                TF_WARN("Joint accessor %d has invalid type %d (expected VEC4) for mesh '%s'",
                        jointsIndices[i],
                        jointAccessor.type,
                        mesh.displayName.c_str());
                return;
            }
        }

        if (weightsIndices[i] >= 0) {
            if (weightsIndices[i] >= static_cast<int>(model.accessors.size())) {
                TF_WARN("Weight accessor index %d out of bounds (length %zu) for mesh '%s'",
                        weightsIndices[i],
                        model.accessors.size(),
                        mesh.displayName.c_str());
                return;
            }
            const tinygltf::Accessor& weightAccessor = model.accessors[weightsIndices[i]];
            if (weightAccessor.type != TINYGLTF_TYPE_VEC4) {
                TF_WARN("Weight accessor %d has invalid type %d (expected VEC4) for mesh '%s'",
                        weightsIndices[i],
                        weightAccessor.type,
                        mesh.displayName.c_str());
                return;
            }
        }
    }

    // validate the joint indices and weights counts match
    for (int i = 0; i < numJointSets; ++i) {
        if (jointCounts[i] != weightCounts[i] || (i > 0 && jointCounts[i] != jointCounts[0])) {
            TF_WARN("Mismatch number of joint indices and weights for mesh '%s'",
                    mesh.displayName.c_str());
            return;
        }
    }

    const size_t vertexCount = jointCounts[0];

    mesh.joints = PXR_NS::VtArray<int>(vertexCount * numJointSets * 4);
    mesh.weights = PXR_NS::VtArray<float>(vertexCount * numJointSets * 4);

    if (numJointSets == 1) {
        readAccessorInts(model, jointsIndices[0], mesh.joints);
        readAccessorDataToFloat(model,
                                weightsIndices[0],
                                reinterpret_cast<float*>(mesh.weights.data()),
                                mesh.weights.size());
    } else {
        // read each pair of joint indices and weights
        PXR_NS::VtArray<int> joints[MaxJointWeightSets];
        PXR_NS::VtArray<float> weights[MaxJointWeightSets];
        for (int i = 0; i < numJointSets; ++i) {
            joints[i].resize(vertexCount * 4);
            readAccessorInts(model, jointsIndices[i], joints[i]);
            weights[i].resize(vertexCount * 4);
            readAccessorDataToFloat(model,
                                    weightsIndices[i],
                                    reinterpret_cast<float*>(weights[i].data()),
                                    weights[i].size());
        }

        // combine the 4 values of joint indices and weights for each set of values into a
        // contiguous set of N*4 values per vertex
        int* jointsDst = reinterpret_cast<int*>(mesh.joints.data());
        float* weightsDst = reinterpret_cast<float*>(mesh.weights.data());
        for (size_t i = 0; i < vertexCount; ++i) {
            for (int j = 0; j < numJointSets; ++j) {
                memcpy(jointsDst, joints[j].data() + 4 * i, 4 * sizeof(int));
                memcpy(weightsDst, weights[j].data() + 4 * i, 4 * sizeof(float));
                jointsDst += 4;
                weightsDst += 4;
            }
        }
    }

    mesh.isRigid = false;
    mesh.influenceCount = numJointSets * 4;
}

/**
 * Helper function to extract the indices from the GLTF. If none are found, artificially create
 * them, assuming points define sequential triangles.
 *
 * @param model The tinygltf model containing the GLTF data, from which to extract the indices
 * @param indicesIndex The index of the accessor for the indices of the primitive. If this is
 *                     negative, then there is assumed to be no index data
 * @param numVertices The number of vertices in the mesh, for use in creating artificial indices
 *                    if none are found
 * @param dst The VtArray of ints to store the indices in. This array will be resized and
 * rewritten
 */
void
getIndices(const tinygltf::Model& model,
           int indicesIndex,
           size_t numVertices,
           PXR_NS::VtArray<int>& dst)
{
    if (indicesIndex >= 0 && accessorDataFitsBufferView(model, indicesIndex)) {
        dst.resize(getAccessorElementCount(model, indicesIndex));
        // Mesh indices can only be scalar
        constexpr bool isScalar = true;
        readAccessorInts(model, indicesIndex, dst, isScalar);
    } else {
        // A negative index means there is no index accessor. A present-but-invalid accessor
        // (whose declared count does not fit its buffer view) must NOT be trusted to size dst:
        // accessor.count is attacker-controlled and resizing to a bogus multi-billion count
        // allocates gigabytes before any data is read, a memory-exhaustion DoS. In both cases
        // fall back to sequential indices over the actual vertex count.
        if (indicesIndex >= 0) {
            TF_WARN("Index accessor %d does not fit its buffer view; ignoring the declared index "
                    "count and generating sequential indices for %zu vertices",
                    indicesIndex,
                    numVertices);
        }
        dst.resize(numVertices);

        // Fills dst with increasing values starting at 0
        std::iota(dst.begin(), dst.end(), 0);
    }
}

// Keeps only the whole triangles of a triangle list whose vertices all exist. A trailing partial
// triangle or an index past the last vertex would otherwise author a mesh whose topology does not
// match its points.
static void
removeIncompleteTriangles(PXR_NS::VtArray<int>& indices,
                          size_t numVertices,
                          const std::string& meshName)
{
    const size_t triangleCount = indices.size() / 3;
    size_t kept = 0;
    for (size_t t = 0; t < triangleCount; t++) {
        const int a = indices[3 * t];
        const int b = indices[3 * t + 1];
        const int c = indices[3 * t + 2];
        if (a < 0 || b < 0 || c < 0 || static_cast<size_t>(a) >= numVertices ||
            static_cast<size_t>(b) >= numVertices || static_cast<size_t>(c) >= numVertices) {
            continue;
        }
        indices[3 * kept] = a;
        indices[3 * kept + 1] = b;
        indices[3 * kept + 2] = c;
        kept++;
    }
    if (kept != triangleCount || indices.size() % 3 != 0) {
        TF_WARN("Mesh '%s': dropped %zu incomplete or out-of-range triangle(s) and %zu trailing "
                "index(es)",
                meshName.c_str(),
                triangleCount - kept,
                indices.size() % 3);
        indices.resize(3 * kept);
    }
}

// Whether the byteCount bytes at byteOffset of a buffer view lie inside the view and its buffer
static bool
bufferViewHolds(const tinygltf::Model& model, int viewIndex, size_t byteOffset, size_t byteCount)
{
    if (viewIndex < 0 || static_cast<size_t>(viewIndex) >= model.bufferViews.size()) {
        return false;
    }
    const tinygltf::BufferView& view = model.bufferViews[viewIndex];
    if (view.buffer < 0 || static_cast<size_t>(view.buffer) >= model.buffers.size()) {
        return false;
    }
    const size_t bufferSize = model.buffers[view.buffer].data.size();
    return view.byteOffset <= bufferSize && view.byteLength <= bufferSize - view.byteOffset &&
           byteOffset <= view.byteLength && byteCount <= view.byteLength - byteOffset;
}

// Whether the sparse indices and values of an accessor, if it has any, fit their buffer views
static bool
sparseDataFits(const tinygltf::Model& model, const tinygltf::Accessor& accessor)
{
    const auto& sparse = accessor.sparse;
    if (!sparse.isSparse) {
        return true;
    }
    const int indexType = sparse.indices.componentType;
    if (sparse.count < 0 || static_cast<size_t>(sparse.count) > accessor.count ||
        (indexType != TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE &&
         indexType != TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT &&
         indexType != TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT)) {
        return false;
    }
    const size_t count = static_cast<size_t>(sparse.count);
    const size_t indexSize = tinygltf::GetComponentSizeInBytes(indexType);
    const size_t elementSize = tinygltf::GetComponentSizeInBytes(accessor.componentType) *
                               tinygltf::GetNumComponentsInType(accessor.type);
    // sparse.count is an int, so the byte counts cannot overflow
    return elementSize > 0 &&
           bufferViewHolds(
             model, sparse.indices.bufferView, sparse.indices.byteOffset, count * indexSize) &&
           bufferViewHolds(
             model, sparse.values.bufferView, sparse.values.byteOffset, count * elementSize);
}

// Validate that a vertex-attribute accessor has the glTF type expected by its destination layout
// before its data is sized and read. The POSITION/NORMAL/TANGENT/TEXCOORD destination buffers are
// sized from the GLTF semantic (VEC3/VEC3/VEC4/VEC2), but readAccessorDataToFloat copies bytes
// according to the file-declared accessor.type; a mismatch (e.g. POSITION referencing a MAT4
// accessor) overflows the destination. This mirrors the existing JOINTS/WEIGHTS validation.
static bool
validateAttributeAccessorType(const tinygltf::Model& model,
                              int accessorIndex,
                              int expectedType,
                              const char* semantic,
                              const std::string& meshName)
{
    if (accessorIndex < 0)
        return false;
    if (accessorIndex >= static_cast<int>(model.accessors.size())) {
        TF_WARN("%s accessor index %d out of bounds (length %zu) for mesh '%s'",
                semantic,
                accessorIndex,
                model.accessors.size(),
                meshName.c_str());
        return false;
    }
    const tinygltf::Accessor& accessor = model.accessors[accessorIndex];
    if (accessor.type != expectedType) {
        TF_WARN(
          "%s accessor %d has invalid type %d (expected %d) for mesh '%s'. Skipping attribute "
          "to prevent buffer overflow.",
          semantic,
          accessorIndex,
          accessor.type,
          expectedType,
          meshName.c_str());
        return false;
    }
    if (!sparseDataFits(model, accessor)) {
        TF_WARN("%s accessor %d has sparse data outside its buffer views for mesh '%s'. Skipping "
                "attribute.",
                semantic,
                accessorIndex,
                meshName.c_str());
        return false;
    }
    return true;
}

// Points and curves have no vertex indices in USD: replaces each vertex attribute of the mesh with
// its values at `mesh.indices`, in index order, and clears the indices.
void
expandIndexedVertices(Mesh& mesh)
{
    const size_t vertexCount = mesh.points.size();
    auto expand = [&](auto& values, size_t elementSize = 1) {
        if (values.size() != vertexCount * elementSize) {
            return;
        }
        std::remove_reference_t<decltype(values)> expanded(mesh.indices.size() * elementSize);
        for (size_t i = 0; i < mesh.indices.size(); i++) {
            for (size_t k = 0; k < elementSize; k++) {
                expanded[i * elementSize + k] = values[mesh.indices[i] * elementSize + k];
            }
        }
        values = std::move(expanded);
    };
    expand(mesh.normals.values);
    expand(mesh.tangents.values);
    expand(mesh.bitangents.values);
    expand(mesh.uvs.values);
    for (Primvar<GfVec2f>& uvs : mesh.extraUVSets) {
        expand(uvs.values);
    }
    for (Primvar<GfVec3f>& colors : mesh.colors) {
        expand(colors.values);
    }
    for (Primvar<float>& opacities : mesh.opacities) {
        expand(opacities.values);
    }
    expand(mesh.joints, mesh.influenceCount);
    expand(mesh.weights, mesh.influenceCount);
    expand(mesh.points);
    mesh.indices.clear();
}

// glTF leaves the size of points and lines to the viewer, and USD falls back to a width of one
// unit: sets the widths to a thousandth of the primitive's size.
void
setPointWidths(Mesh& mesh)
{
    GfRange3f bounds;
    for (const GfVec3f& point : mesh.points) {
        bounds.UnionWith(point);
    }
    const float size = bounds.IsEmpty() ? 0.0f : bounds.GetSize().GetLength();
    if (size > 0.0f) {
        mesh.pointWidths.assign(mesh.points.size(), size / 1000.0f);
    }
}

// Reads the KHR_materials_variants mappings of a primitive: the material that each variant binds
// in place of the primitive's material.
void
importMaterialVariantMappings(ImportGltfContext& ctx,
                              const tinygltf::Primitive& primitive,
                              Mesh& mesh)
{
    auto ext = primitive.extensions.find("KHR_materials_variants");
    if (ext == primitive.extensions.end() || !ext->second.Has("mappings")) {
        return;
    }
    const tinygltf::Value& mappings = ext->second.Get("mappings");
    for (size_t i = 0; i < mappings.ArrayLen(); i++) {
        const tinygltf::Value& mapping = mappings.Get(static_cast<int>(i));
        const tinygltf::Value& materialValue = mapping.Get("material");
        const int material = materialValue.IsNumber() ? materialValue.GetNumberAsInt() : -1;
        if (material < 0 || material >= static_cast<int>(ctx.gltf->materials.size())) {
            TF_WARN("Encountered GLTF material variant mapping with an invalid material\n");
            continue;
        }
        const tinygltf::Value& variants = mapping.Get("variants");
        for (size_t j = 0; j < variants.ArrayLen(); j++) {
            const int variant = variants.Get(static_cast<int>(j)).GetNumberAsInt();
            if (variant < 0 || variant >= static_cast<int>(ctx.usd->materialVariants.size())) {
                TF_WARN("Encountered GLTF material variant mapping with an out of bounds "
                        "variant index %d\n",
                        variant);
                continue;
            }
            mesh.variantMaterials[variant] = material;
        }
    }
}

void
importMeshes(ImportGltfContext& ctx)
{
    // KHR_materials_variants names the variants once for the asset; primitives map them to
    // materials
    auto variantsExt = ctx.gltf->extensions.find("KHR_materials_variants");
    if (variantsExt != ctx.gltf->extensions.end()) {
        const tinygltf::Value& variants = variantsExt->second.Get("variants");
        for (size_t i = 0; i < variants.ArrayLen(); i++) {
            const tinygltf::Value& name = variants.Get(static_cast<int>(i)).Get("name");
            ctx.usd->materialVariants.push_back(name.IsString() ? name.Get<std::string>() : "");
        }
    }

    ctx.meshes.resize(ctx.gltf->meshes.size());
    ctx.meshUseCount.resize(ctx.gltf->meshes.size(), 0);
    for (size_t i = 0; i < ctx.gltf->meshes.size(); i++) {
        const tinygltf::Mesh& gmesh = ctx.gltf->meshes[i];
        ctx.meshes[i].resize(gmesh.primitives.size());
        for (size_t j = 0; j < gmesh.primitives.size(); j++) {

            // TODO: Combine primitives into a single large mesh if possible. When different
            // primitives have different materials, use a mesh subset to store this information.
            // Be aware of properly combining UV subsets

            const tinygltf::Primitive& primitive = gmesh.primitives[j];

            // Get accessor indices before adding mesh (for early validation)
            int positionsIndex = getPrimitiveAttribute(primitive, "POSITION");
            int normalsIndex = getPrimitiveAttribute(primitive, "NORMAL");
            int tangentsIndex = getPrimitiveAttribute(primitive, "TANGENT");
            int uvsIndex = getPrimitiveAttribute(primitive, "TEXCOORD_0");
            int indicesIndex = primitive.indices;

            // Get vertex count for validation
            size_t vertexCount = getAccessorElementCount(*ctx.gltf, positionsIndex);

            // Pre-validate indices before loading mesh data
            bool skipLoadingData = false;

            // POSITION must be VEC3; its accessor sizes mesh.points and is read as float. A
            // mismatched accessor.type would overflow the destination, so skip the whole mesh.
            if (positionsIndex >= 0 &&
                !validateAttributeAccessorType(
                  *ctx.gltf, positionsIndex, TINYGLTF_TYPE_VEC3, "POSITION", gmesh.name)) {
                skipLoadingData = true;
            } else if (positionsIndex >= 0 &&
                       !accessorDataFitsBufferView(*ctx.gltf, positionsIndex)) {
                TF_WARN("Mesh '%s' primitive %zu: POSITION accessor %d does not fit its buffer "
                        "view. Skipping the primitive.",
                        gmesh.name.c_str(),
                        j,
                        positionsIndex);
                skipLoadingData = true;
            }

            // Like the positions, indices that cannot be read skip the primitive
            if (indicesIndex >= 0 && !skipLoadingData) {
                const bool known = static_cast<size_t>(indicesIndex) < ctx.gltf->accessors.size();
                const int type = known ? ctx.gltf->accessors[indicesIndex].componentType : 0;
                if (!known || !accessorDataFitsBufferView(*ctx.gltf, indicesIndex) ||
                    (type != TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE &&
                     type != TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT &&
                     type != TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT)) {
                    TF_WARN("Mesh '%s' primitive %zu: index accessor %d cannot be read. Skipping "
                            "the primitive.",
                            gmesh.name.c_str(),
                            j,
                            indicesIndex);
                    skipLoadingData = true;
                }
            }

            // Triangles with a vertex that does not exist are dropped below, without the others
            const bool hasTriangles = primitive.mode == TINYGLTF_MODE_TRIANGLES ||
                                      primitive.mode == TINYGLTF_MODE_TRIANGLE_STRIP ||
                                      primitive.mode == TINYGLTF_MODE_TRIANGLE_FAN;
            if (indicesIndex >= 0 && !hasTriangles && !skipLoadingData) {
                PXR_NS::VtArray<int> tempIndices;
                getIndices(*ctx.gltf, indicesIndex, vertexCount, tempIndices);

                if (!tempIndices.empty() && vertexCount > 0) {
                    int maxIndex = *std::max_element(tempIndices.begin(), tempIndices.end());
                    if (maxIndex >= static_cast<int>(vertexCount)) {
                        TF_WARN("Mesh '%s' primitive %zu has indices (max %d) exceeding vertex "
                                "count (%zu). Creating empty mesh to prevent crash.",
                                gmesh.name.c_str(),
                                j,
                                maxIndex,
                                vertexCount);
                        skipLoadingData = true;
                    }
                }
            }

            // Always add mesh (even if invalid) to maintain index consistency
            // If invalid, we'll leave it empty
            auto [meshIndex, mesh] = ctx.usd->addMesh();
            ctx.meshes[i][j] = meshIndex;

            // Skip loading data if validation failed - leave mesh empty
            if (skipLoadingData) {
                continue;
            }
            mesh.displayName = gmesh.name;
            // When we have multiple GLTF primitives that we turn into meshes, we create names that
            // are derived from the primitive index instead of just duplicating the name.
            if (gmesh.primitives.size() > 1) {
                mesh.displayName = mesh.displayName + "_primitive" + std::to_string(j);
            }

            // POSITION is required in GLTF (accessor type validated as VEC3 above)
            mesh.points =
              PXR_NS::VtArray<PXR_NS::GfVec3f>(getAccessorElementCount(*ctx.gltf, positionsIndex));
            readAccessorDataToFloat(*ctx.gltf,
                                    positionsIndex,
                                    reinterpret_cast<float*>(mesh.points.data()),
                                    mesh.points.size() * 3);

            // NORMAL is optional - only read if present
            if (normalsIndex >= 0 &&
                validateAttributeAccessorType(
                  *ctx.gltf, normalsIndex, TINYGLTF_TYPE_VEC3, "NORMAL", mesh.displayName)) {
                mesh.normals.values = PXR_NS::VtArray<PXR_NS::GfVec3f>(
                  getAccessorElementCount(*ctx.gltf, normalsIndex));
                readAccessorDataToFloat(*ctx.gltf,
                                        normalsIndex,
                                        reinterpret_cast<float*>(mesh.normals.values.data()),
                                        mesh.normals.values.size() * 3);
                mesh.normals.interpolation = UsdGeomTokens->vertex;
            }

            // TANGENT is optional - only read if present
            if (tangentsIndex >= 0 &&
                validateAttributeAccessorType(
                  *ctx.gltf, tangentsIndex, TINYGLTF_TYPE_VEC4, "TANGENT", mesh.displayName)) {
                mesh.tangents.values = PXR_NS::VtArray<PXR_NS::GfVec4f>(
                  getAccessorElementCount(*ctx.gltf, tangentsIndex));
                readAccessorDataToFloat(*ctx.gltf,
                                        tangentsIndex,
                                        reinterpret_cast<float*>(mesh.tangents.values.data()),
                                        mesh.tangents.values.size() * 4);
                mesh.tangents.interpolation = UsdGeomTokens->vertex;

                // GLTF tangent format: (x, y, z, w) where w is handedness (+1 or -1)
                // Binormal = cross(normal, tangent.xyz) * tangent.w
                // Only compute bitangents if explicitly requested
                if (ctx.options->computeBitangents &&
                    mesh.normals.values.size() == mesh.tangents.values.size()) {
                    mesh.bitangents.values.resize(mesh.tangents.values.size());
                    for (size_t k = 0; k < mesh.tangents.values.size(); k++) {
                        const PXR_NS::GfVec3f& normal = mesh.normals.values[k];
                        const PXR_NS::GfVec4f& tangent = mesh.tangents.values[k];
                        PXR_NS::GfVec3f tangentXYZ(tangent[0], tangent[1], tangent[2]);
                        float handedness = tangent[3];

                        if (std::abs(handedness) < 0.5f) {
                            TF_WARN("Invalid handedness value %f in tangent data, assuming +1",
                                    handedness);
                            handedness = 1.0f;
                        } else {
                            handedness = handedness >= 0.0f ? 1.0f : -1.0f;
                        }

                        // Compute bitangent using cross product: normal × tangentXYZ
                        PXR_NS::GfVec3f crossProduct(
                          normal[1] * tangentXYZ[2] -
                            normal[2] * tangentXYZ[1], // x = ny*tz - nz*ty
                          normal[2] * tangentXYZ[0] -
                            normal[0] * tangentXYZ[2],                          // y = nz*tx - nx*tz
                          normal[0] * tangentXYZ[1] - normal[1] * tangentXYZ[0] // z = nx*ty - ny*tx
                        );
                        mesh.bitangents.values[k] = crossProduct * handedness;
                    }
                    mesh.bitangents.interpolation = UsdGeomTokens->vertex;
                } else if (ctx.options->computeBitangents && mesh.normals.values.size() > 0) {
                    TF_WARN(
                      "Tangent and normal vertex counts don't match (%zu tangents, %zu normals). "
                      "Skipping bitangent computation.",
                      mesh.tangents.values.size(),
                      mesh.normals.values.size());
                }
            }

            // TEXCOORD_0 is optional - only read if present
            if (uvsIndex >= 0 &&
                validateAttributeAccessorType(
                  *ctx.gltf, uvsIndex, TINYGLTF_TYPE_VEC2, "TEXCOORD_0", mesh.displayName)) {
                mesh.uvs.values =
                  PXR_NS::VtArray<PXR_NS::GfVec2f>(getAccessorElementCount(*ctx.gltf, uvsIndex));
                readAccessorDataToFloat(*ctx.gltf,
                                        uvsIndex,
                                        reinterpret_cast<float*>(mesh.uvs.values.data()),
                                        mesh.uvs.values.size() * 2);

                // Validate UV coordinates - clean out NaN/Inf values
                size_t invalidCount = 0;
                for (auto& uv : mesh.uvs.values) {
                    bool invalid = std::isnan(uv[0]) || std::isinf(uv[0]) || std::isnan(uv[1]) ||
                                   std::isinf(uv[1]);
                    if (invalid) {
                        uv[0] = 0.0f;
                        uv[1] = 0.0f;
                        invalidCount++;
                    }
                }
                if (invalidCount > 0) {
                    TF_WARN("Mesh '%s' has %zu invalid UV coordinates (NaN/Inf). "
                            "These have been reset to (0,0) to prevent rendering issues.",
                            mesh.displayName.c_str(),
                            invalidCount);
                }

                // Flip V coordinates for glTF files to match USD convention
                for (auto& uv : mesh.uvs.values) {
                    uv[1] = 1.0f - uv[1];
                }
                mesh.uvs.interpolation = UsdGeomTokens->vertex;
            }

            // if there is one uv set, check for more
            if (uvsIndex >= 0 && mesh.uvs.values.size()) {
                // this is an infinite loop but will exit when TEXCOORD_n is not found
                for (int n = 1; true; n++) {
                    int uvsIndex =
                      getPrimitiveAttribute(primitive, "TEXCOORD_" + std::to_string(n));
                    if (uvsIndex < 0)
                        break;

                    // Stop reading additional UV sets on a type mismatch; continuing would
                    // misalign extraUVSets indices and an invalid accessor.type would overflow.
                    if (!validateAttributeAccessorType(*ctx.gltf,
                                                       uvsIndex,
                                                       TINYGLTF_TYPE_VEC2,
                                                       ("TEXCOORD_" + std::to_string(n)).c_str(),
                                                       mesh.displayName))
                        break;

                    // add a new primvar for the additional UV set
                    mesh.extraUVSets.push_back(Primvar<PXR_NS::GfVec2f>());
                    Primvar<PXR_NS::GfVec2f>& uvs = mesh.extraUVSets[n - 1];
                    uvs.values = PXR_NS::VtArray<PXR_NS::GfVec2f>(
                      getAccessorElementCount(*ctx.gltf, uvsIndex));
                    readAccessorDataToFloat(*ctx.gltf,
                                            uvsIndex,
                                            reinterpret_cast<float*>(uvs.values.data()),
                                            uvs.values.size() * 2);

                    // Validate UV coordinates for extra UV sets - clean out NaN/Inf values
                    size_t invalidCount = 0;
                    for (auto& uv : uvs.values) {
                        bool invalid = std::isnan(uv[0]) || std::isinf(uv[0]) ||
                                       std::isnan(uv[1]) || std::isinf(uv[1]);
                        if (invalid) {
                            uv[0] = 0.0f;
                            uv[1] = 0.0f;
                            invalidCount++;
                        }
                    }
                    if (invalidCount > 0) {
                        TF_WARN("Mesh '%s' TEXCOORD_%d has %zu invalid UV coordinates (NaN/Inf). "
                                "These have been reset to (0,0).",
                                mesh.displayName.c_str(),
                                n,
                                invalidCount);
                    }

                    // Flip V coordinates for additional UV sets as well
                    for (auto& uv : uvs.values) {
                        uv[1] = 1.0f - uv[1];
                    }
                    uvs.interpolation = UsdGeomTokens->vertex;
                }
            }

            switch (primitive.mode) {
                case TINYGLTF_MODE_TRIANGLES:
                    getIndices(*ctx.gltf, indicesIndex, mesh.points.size(), mesh.indices);

                    if (mesh.indices.size() < 3) {
                        TF_WARN("GLTF TRIANGLE primitive has fewer than 3 indices\n");
                    }
                    if (mesh.indices.size() % 3 != 0) {
                        TF_WARN("GLTF TRIANGLE primitive has a number of indices not divisible "
                                "by 3\n");
                    }

                    break;
                case TINYGLTF_MODE_TRIANGLE_STRIP: {
                    PXR_NS::VtArray<int> stripIndices;
                    getIndices(*ctx.gltf, indicesIndex, mesh.points.size(), stripIndices);

                    if (stripIndices.size() < 3) {
                        TF_WARN("GLTF TRIANGLE_STRIP primitive has fewer than 3 indices\n");
                    } else {
                        mesh.indices.resize(3 * (stripIndices.size() - 2));
                        for (size_t i = 0; i < stripIndices.size() - 2; i++) {
                            mesh.indices[3 * i] = stripIndices[i];
                            mesh.indices[3 * i + 1] = stripIndices[i + 1 + (i % 2)];
                            mesh.indices[3 * i + 2] = stripIndices[i + 2 - (i % 2)];
                        }
                    }

                    break;
                }
                case TINYGLTF_MODE_TRIANGLE_FAN: {
                    PXR_NS::VtArray<int> fanIndices;
                    getIndices(*ctx.gltf, indicesIndex, mesh.points.size(), fanIndices);

                    if (fanIndices.size() < 3) {
                        TF_WARN("GLTF TRIANGLE_FAN primitive has fewer than 3 indices\n");
                    } else {
                        mesh.indices.resize(3 * (fanIndices.size() - 2));
                        for (size_t i = 0; i < fanIndices.size() - 2; i++) {
                            mesh.indices[3 * i] = fanIndices[i + 1];
                            mesh.indices[3 * i + 1] = fanIndices[i + 2];
                            mesh.indices[3 * i + 2] = fanIndices[0];
                        }
                    }

                    break;
                }
                case TINYGLTF_MODE_POINTS:
                    getIndices(*ctx.gltf, indicesIndex, mesh.points.size(), mesh.indices);
                    mesh.asPoints = true;

                    break;
                case TINYGLTF_MODE_LINE:
                    getIndices(*ctx.gltf, indicesIndex, mesh.points.size(), mesh.indices);
                    mesh.asCurves = true;

                    if (mesh.indices.size() % 2 != 0) {
                        TF_WARN("GLTF LINES primitive has an odd number of indices\n");
                        mesh.indices.pop_back();
                    }
                    mesh.faces = PXR_NS::VtArray<int>(mesh.indices.size() / 2, 2);

                    break;
                case TINYGLTF_MODE_LINE_LOOP:
                case TINYGLTF_MODE_LINE_STRIP:
                    getIndices(*ctx.gltf, indicesIndex, mesh.points.size(), mesh.indices);
                    mesh.asCurves = true;

                    if (mesh.indices.size() < 2) {
                        TF_WARN("GLTF LINE_STRIP or LINE_LOOP primitive has fewer than 2 "
                                "indices\n");
                        mesh.indices.clear();
                        break;
                    }
                    // A loop is a strip that returns to its first vertex
                    if (primitive.mode == TINYGLTF_MODE_LINE_LOOP) {
                        mesh.indices.push_back(mesh.indices[0]);
                    }
                    mesh.faces = PXR_NS::VtArray<int>(1, mesh.indices.size());

                    break;
                default:
                    TF_WARN("Encountered GLTF primitive with unsupported mode %d\n",
                            primitive.mode);

                    break;
            }
            if (!mesh.asPoints && !mesh.asCurves) {
                removeIncompleteTriangles(mesh.indices, mesh.points.size(), mesh.displayName);
                mesh.faces = PXR_NS::VtArray<int>(mesh.indices.size() / 3, 3);
            }

            importMeshJointWeights(*ctx.gltf, primitive, mesh);

            VtVec3fArray color;
            VtFloatArray opacity;
            readColor(*ctx.gltf, primitive, color, opacity);
            if (color.size()) {
                auto [colorIndex, colorPV] = ctx.usd->addColorSet(meshIndex);
                colorPV.values = color;
                colorPV.interpolation = UsdGeomTokens->vertex;
            }
            if (opacity.size()) {
                auto [opacityIndex, opacityPV] = ctx.usd->addOpacitySet(meshIndex);
                opacityPV.values = opacity;
                opacityPV.interpolation = UsdGeomTokens->vertex;
            }
            if (mesh.asPoints || mesh.asCurves) {
                expandIndexedVertices(mesh);
                setPointWidths(mesh);
            }
            if (primitive.material >= 0) {
                if (static_cast<int>(ctx.gltf->materials.size()) > primitive.material) {
                    mesh.material = primitive.material;
                    mesh.doubleSided = ctx.gltf->materials[primitive.material].doubleSided;
                } else {
                    TF_WARN("Encountered GLTF primitive with an out of bounds material index %d\n",
                            primitive.material);
                }
            } else if (ctx.options->importMaterials) {
                mesh.material = importDefaultMaterial(ctx);
            }
            if (mesh.material >= 0) {
                // glTF multiplies the base color by COLOR_0, and the alpha by its alpha unless the
                // material is opaque. The default material is opaque.
                const bool multiplyColor = !color.empty();
                const bool multiplyOpacity =
                  !opacity.empty() && primitive.material >= 0 &&
                  ctx.gltf->materials[primitive.material].alphaMode != "OPAQUE";
                const size_t materialIndex = mesh.material;
                if (materialIndex < ctx.usd->openPbrMaterials.size()) {
                    OpenPbrMaterial& m = ctx.usd->openPbrMaterials[materialIndex];
                    m.multiplyDisplayColor |= multiplyColor;
                    m.multiplyDisplayOpacity |= multiplyOpacity;
                } else if (materialIndex < ctx.usd->materials.size()) {
                    Material& m = ctx.usd->materials[materialIndex];
                    m.multiplyDisplayColor |= multiplyColor;
                    m.multiplyDisplayOpacity |= multiplyOpacity;
                }
            }
            importMaterialVariantMappings(ctx, primitive, mesh);
        }
    }
}

// Traverses the glTF nodes to construct names appropriate for UsdSkel API consumption
// (for the Skeleton::joints attribute), of the form:  n0/n1/n2...
bool
_buildSkeletonNodeNames(ImportGltfContext& ctx,
                        int parentIndex,
                        int nodeIndex,
                        std::unordered_set<int>& traversedNodes)
{
    if (traversedNodes.count(nodeIndex) > 0) {
        TF_WARN("Node index %d is already traversed, skipping", nodeIndex);
        return false;
    }
    traversedNodes.insert(nodeIndex);

    // First, we'll build the name for the node
    std::string name = "n" + std::to_string(nodeIndex);
    if (parentIndex >= 0) {
        auto parentIt = ctx.skeletonNodeNames.find(parentIndex);
        if (parentIt != ctx.skeletonNodeNames.end()) {
            name = parentIt->second + "/" + name;
        }
    }
    ctx.skeletonNodeNames[nodeIndex] = name;

    // Then we'll check if the node index is valid
    if (nodeIndex < 0 || static_cast<size_t>(nodeIndex) >= ctx.gltf->nodes.size()) {
        TF_WARN("Node index %d out of bounds (length %zu)", nodeIndex, ctx.gltf->nodes.size());

        // This is a bad node index, so we won't look for children.
        return false;
    }

    const tinygltf::Node& node = ctx.gltf->nodes[nodeIndex];
    for (size_t i = 0; i < node.children.size(); i++) {
        _buildSkeletonNodeNames(ctx, nodeIndex, node.children[i], traversedNodes);
    }

    return true;
};

// The transform of a glTF node relative to its parent
PXR_NS::GfMatrix4d
getLocalTransform(const tinygltf::Node& node)
{
    if (node.matrix.size() >= 16) {
        PXR_NS::GfMatrix4d matrix;
        copyMatrix(node.matrix, matrix);
        return matrix;
    }
    PXR_NS::GfVec3d t =
      node.translation.size() >= 3
        ? PXR_NS::GfVec3d(node.translation[0], node.translation[1], node.translation[2])
        : PXR_NS::GfVec3d(0);
    PXR_NS::GfRotation r =
      node.rotation.size() >= 4
        ? PXR_NS::GfQuatd(node.rotation[3], node.rotation[0], node.rotation[1], node.rotation[2])
        : PXR_NS::GfQuatd(0);
    PXR_NS::GfVec3d s = node.scale.size() >= 3
                          ? PXR_NS::GfVec3d(node.scale[0], node.scale[1], node.scale[2])
                          : PXR_NS::GfVec3d(1);
    return PXR_NS::GfMatrix4d().SetScale(s) * PXR_NS::GfMatrix4d(r, t);
}

// Import skeletons from gltf.
// Generate UsdSkel API node names.
// Then traverse all glTF skins and assembles skeleton data in the Usdata cache.
// This doesn't specify instantiation of any skeletons, which is done by importNodes.
// It's ok that importNodes runs before this one, because the skins and skeletons counts are
// equal.
void
importSkeletons(ImportGltfContext& ctx)
{
    std::unordered_set<int> traversedNodes;
    for (const tinygltf::Scene& scene : ctx.gltf->scenes) {
        for (int rootNodeIndex : scene.nodes) {
            _buildSkeletonNodeNames(ctx, -1, rootNodeIndex, traversedNodes);
        }
    }

    // ctx.usd->skeletons was resized at the very start to match the size of ctx.gltf->skins,
    // but let's make sure it's still the same size.
    if (ctx.usd->skeletons.size() != ctx.gltf->skins.size()) {
        TF_CODING_ERROR("usd->skeletons size (%zu) does not match gltf->skins size (%zu)",
                        ctx.usd->skeletons.size(),
                        ctx.gltf->skins.size());
    }

    // Then build the skeletons
    for (size_t skinIndex = 0; skinIndex < ctx.gltf->skins.size(); skinIndex++) {
        const tinygltf::Skin& skin = ctx.gltf->skins[skinIndex];

        const std::vector<int>& skeletonNodes = ctx.skeletonNodes[skinIndex];

        Skeleton& skeleton = ctx.usd->skeletons[skinIndex];

        // Populate the skeleton with the data from the skin
        const PXR_NS::GfMatrix4d identity(1);
        skeleton.displayName = skin.name;
        skeleton.joints = PXR_NS::VtTokenArray(skeletonNodes.size());
        skeleton.jointNames = PXR_NS::VtTokenArray(skeletonNodes.size());
        skeleton.restTransforms = PXR_NS::VtMatrix4dArray(skeletonNodes.size(), identity);
        skeleton.bindTransforms = PXR_NS::VtMatrix4dArray(skeletonNodes.size(), identity);

        // Populate the skeleton with the data from the skin's joints
        for (size_t jointIdx = 0; jointIdx < skeletonNodes.size(); jointIdx++) {
            int nodeIndex = skeletonNodes[jointIdx];

            // Validate node index BEFORE using it to prevent out-of-bounds access
            if (nodeIndex < 0 || nodeIndex >= static_cast<int>(ctx.gltf->nodes.size())) {
                TF_WARN("Skin joint index %d out of bounds (must be 0-%zu) for skin '%s'",
                        nodeIndex,
                        ctx.gltf->nodes.size() - 1,
                        skin.name.c_str());

                // Create placeholder for bad joint index
                skeleton.joints[jointIdx] =
                  PXR_NS::TfToken("bad_index_node_" + std::to_string(nodeIndex));
                skeleton.jointNames[jointIdx] =
                  PXR_NS::TfToken("Bad Index Node " + std::to_string(nodeIndex));
                skeleton.restTransforms[jointIdx] = PXR_NS::GfMatrix4d(1);
                skeleton.bindTransforms[jointIdx] = PXR_NS::GfMatrix4d(1);
                continue;
            }

            auto nodeIt = ctx.nodeMap.find(nodeIndex);
            if (nodeIt == ctx.nodeMap.end()) {
                TF_WARN("Could not find USD node index for glTF node %d", nodeIndex);
                continue;
            }

            if (nodeIt->second < 0 || nodeIt->second >= static_cast<int>(ctx.usd->nodes.size())) {
                TF_WARN("USD node index %d out of bounds (length %zu)",
                        nodeIt->second,
                        ctx.usd->nodes.size());
                continue;
            }
            Node& usdNode = ctx.usd->nodes[nodeIt->second];
            usdNode.isJoint = true;

            const tinygltf::Node& node = ctx.gltf->nodes[nodeIndex];

            // Recall all glTF nodes are going to be imported as USD nodes
            // but we still mark this node as a skeleton joint in the cache.

            // We already checked above that the node index is valid
            auto nameIt = ctx.skeletonNodeNames.find(nodeIndex);
            if (nameIt == ctx.skeletonNodeNames.end()) {
                TF_WARN("Could not find skeleton node name for glTF node %d", nodeIndex);
                continue;
            }
            const std::string& name = nameIt->second;
            skeleton.joints[jointIdx] = PXR_NS::TfToken(name);
            skeleton.jointNames[jointIdx] = PXR_NS::TfToken(node.name);
            skeleton.restTransforms[jointIdx] = getLocalTransform(node);
        }

        // Validate and read inverse bind matrices accessor
        // Only process if inverseBindMatrices is provided (>= 0)
        if (skin.inverseBindMatrices >= 0) {
            // Validate accessor index bounds
            if (skin.inverseBindMatrices >= static_cast<int>(ctx.gltf->accessors.size())) {
                TF_WARN("Inverse bind matrices accessor index %d out of bounds (length %zu) for "
                        "skin '%s'",
                        skin.inverseBindMatrices,
                        ctx.gltf->accessors.size(),
                        skeleton.displayName.c_str());
                continue;
            }

            const tinygltf::Accessor& ibmAccessor = ctx.gltf->accessors[skin.inverseBindMatrices];

            // Validate accessor type - must be MAT4 for inverse bind matrices
            if (ibmAccessor.type != TINYGLTF_TYPE_MAT4) {
                TF_WARN("Inverse bind matrices accessor %d has invalid type %d (expected MAT4) for "
                        "skin '%s'",
                        skin.inverseBindMatrices,
                        ibmAccessor.type,
                        skeleton.displayName.c_str());
                continue;
            }

            // Validate that each joint has a matrix, there can be more
            if (ibmAccessor.count < skin.joints.size()) {
                TF_WARN("Inverse bind matrices accessor %d count %zu is less than joints count "
                        "%zu for skin '%s'",
                        skin.inverseBindMatrices,
                        ibmAccessor.count,
                        skin.joints.size(),
                        skeleton.displayName.c_str());
                continue;
            }

            // Validate buffer view index to prevent NULL pointer dereference
            if (ibmAccessor.bufferView < 0 ||
                static_cast<size_t>(ibmAccessor.bufferView) >= ctx.gltf->bufferViews.size()) {
                TF_WARN("Inverse bind matrices accessor %d has invalid buffer view index %d for "
                        "skin '%s'",
                        skin.inverseBindMatrices,
                        ibmAccessor.bufferView,
                        skeleton.displayName.c_str());
                continue;
            }

            // Validate buffer index
            const tinygltf::BufferView& bufferView = ctx.gltf->bufferViews[ibmAccessor.bufferView];
            if (bufferView.buffer < 0 ||
                static_cast<size_t>(bufferView.buffer) >= ctx.gltf->buffers.size()) {
                TF_WARN(
                  "Inverse bind matrices buffer view %d has invalid buffer index %d for skin '%s'",
                  ibmAccessor.bufferView,
                  bufferView.buffer,
                  skeleton.displayName.c_str());
                continue;
            }

            // getAccessorElementCount returns 0 for an accessor that does not fit its buffer view,
            // which would leave inverseBindMatricesFloat empty while the loop below indexes
            // skin.joints.size() elements. Guard against that out-of-bounds read.
            if (!accessorDataFitsBufferView(*ctx.gltf, skin.inverseBindMatrices)) {
                TF_WARN("Inverse bind matrices accessor %d does not fit its buffer view for skin "
                        "'%s'; skipping",
                        skin.inverseBindMatrices,
                        skeleton.displayName.c_str());
                continue;
            }

            // Read inverse bind matrices and compute bind transforms
            PXR_NS::VtArray<PXR_NS::GfMatrix4f> inverseBindMatricesFloat(
              getAccessorElementCount(*ctx.gltf, skin.inverseBindMatrices));
            readAccessorData(*ctx.gltf,
                             skin.inverseBindMatrices,
                             reinterpret_cast<uint8_t*>(inverseBindMatricesFloat.data()),
                             inverseBindMatricesFloat.size() * sizeof(PXR_NS::GfMatrix4f));
            const std::vector<int>& skeletonJoints = ctx.skeletonJoints[skinIndex];
            for (size_t jointIdx = 0; jointIdx < skeletonJoints.size(); jointIdx++) {
                skeleton.bindTransforms[skeletonJoints[jointIdx]] =
                  PXR_NS::GfMatrix4d(inverseBindMatricesFloat[jointIdx]).GetInverse();
            }
        }
        // If inverseBindMatrices is not provided (-1), bind transforms remain at their default
        // (identity)
    }
}

// Helper function to get the expected GLTF type for animation output values
// Returns the expected TINYGLTF_TYPE_* constant for the given USD type
template<typename T>
constexpr int
getExpectedGltfType()
{
    // Default: unsupported type
    return -1;
}

template<>
constexpr int
getExpectedGltfType<PXR_NS::GfVec3f>()
{
    return TINYGLTF_TYPE_VEC3; // For translation and scale
}

template<>
constexpr int
getExpectedGltfType<PXR_NS::GfQuatf>()
{
    return TINYGLTF_TYPE_VEC4; // For rotation (quaternion)
}

// USD interpolates linearly between time samples, rotations along the shorter arc. The other glTF
// interpolations become samples between the keys that come close to them.
constexpr float STEP_DURATION = 1e-4f;      // seconds from a held value to the next one
constexpr float SPLINE_SAMPLE_RATE = 60.0f; // per second
constexpr float MAX_SPLINE_SAMPLES = 64.0f; // between two keys

// Appends the time samples of an animation sampler. For CUBICSPLINE, `keys` has the in-tangent, the
// value and the out-tangent of each time, else the value.
template<typename T>
void
addTimeSamples(const std::string& interpolation,
               const PXR_NS::VtArray<float>& times,
               const PXR_NS::VtArray<T>& keys,
               TimeValues<T>& values)
{
    const bool isStep = interpolation == "STEP";
    const bool isSpline = interpolation == "CUBICSPLINE";
    auto addSample = [&](float time, const T& value) {
        values.times.push_back(time);
        values.values.push_back(value);
    };
    for (size_t k = 0; k < times.size(); k++) {
        if (isStep && k > 0 && times[k] - STEP_DURATION > times[k - 1]) {
            addSample(times[k] - STEP_DURATION, keys[k - 1]);
        }
        addSample(times[k], keys[isSpline ? 3 * k + 1 : k]);
        if (isSpline && k + 1 < times.size()) {
            const float duration = times[k + 1] - times[k];
            const T& v0 = keys[3 * k + 1];
            const T outTangent = keys[3 * k + 2] * duration;
            const T inTangent = keys[3 * k + 3] * duration;
            const T& v1 = keys[3 * k + 4];
            const float count = std::min(std::max(1.0f, std::ceil(duration * SPLINE_SAMPLE_RATE)),
                                         MAX_SPLINE_SAMPLES);
            for (float i = 1; i < count; i++) {
                const float t = i / count;
                const float t2 = t * t;
                const float t3 = t2 * t;
                T value = v0 * (2 * t3 - 3 * t2 + 1) + outTangent * (t3 - 2 * t2 + t) +
                          v1 * (3 * t2 - 2 * t3) + inTangent * (t3 - t2);
                if constexpr (std::is_same_v<T, PXR_NS::GfQuatf>) {
                    value.Normalize();
                }
                addSample(times[k] + t * duration, value);
            }
        }
    }
}

template<typename T>
bool
importChannel(const tinygltf::Model& gltf,
              const tinygltf::AnimationChannel& channel,
              const tinygltf::AnimationSampler& sampler,
              const std::string& name,
              TimeValues<T>& values,
              float& minTime,
              float& maxTime)
{
    if (channel.target_path == name) {
        // Validate animation sampler accessors to prevent buffer overflow attacks
        if (sampler.input < 0 || sampler.input >= static_cast<int>(gltf.accessors.size())) {
            TF_WARN("Animation sampler input accessor index %d out of bounds (length %zu) for "
                    "channel '%s'",
                    sampler.input,
                    gltf.accessors.size(),
                    name.c_str());
            return false;
        }

        if (sampler.output < 0 || sampler.output >= static_cast<int>(gltf.accessors.size())) {
            TF_WARN("Animation sampler output accessor index %d out of bounds (length %zu) for "
                    "channel '%s'",
                    sampler.output,
                    gltf.accessors.size(),
                    name.c_str());
            return false;
        }

        // Validate input accessor type - must be SCALAR for animation timestamps
        // This prevents buffer overflow when reading timestamps into float array
        const tinygltf::Accessor& inputAccessor = gltf.accessors[sampler.input];
        if (inputAccessor.type != TINYGLTF_TYPE_SCALAR) {
            TF_WARN("Animation sampler input accessor %d has invalid type %d (expected SCALAR type "
                    "%d) for channel '%s'",
                    sampler.input,
                    inputAccessor.type,
                    TINYGLTF_TYPE_SCALAR,
                    name.c_str());
            return false;
        }

        // Validate output accessor type - must match expected type for the animation channel
        // This prevents buffer overflow when reading values into typed array
        const tinygltf::Accessor& outputAccessor = gltf.accessors[sampler.output];
        int expectedType = getExpectedGltfType<T>();
        if (outputAccessor.type != expectedType) {
            TF_WARN("Animation sampler output accessor %d has invalid type %d (expected type %d) "
                    "for channel '%s'",
                    sampler.output,
                    outputAccessor.type,
                    expectedType,
                    name.c_str());
            return false;
        }

        int count = getAccessorElementCount(gltf, sampler.input);
        int count2 = getAccessorElementCount(gltf, sampler.output);

        // Validate accessor element counts to prevent buffer access violations
        if (count <= 0) {
            TF_WARN("Animation sampler input accessor %d has invalid count %d for channel '%s'",
                    sampler.input,
                    count,
                    name.c_str());
            return false;
        }
        if (count2 <= 0) {
            TF_WARN("Animation sampler output accessor %d has invalid count %d for channel '%s'",
                    sampler.output,
                    count2,
                    name.c_str());
            return false;
        }

        // Per the glTF 2.0 spec, an animation sampler's input and output accessors
        // must have the same element count for STEP/LINEAR interpolation, and the output
        // has two tangents per value for CUBICSPLINE. Mismatched counts would cause
        // out-of-bounds reads of the values.
        const size_t valuesPerTime = sampler.interpolation == "CUBICSPLINE" ? 3 : 1;
        if (count * valuesPerTime != static_cast<size_t>(count2)) {
            TF_WARN("Animation sampler input count %d does not match output count %d for "
                    "channel '%s'; rejecting sampler",
                    count,
                    count2,
                    name.c_str());
            return false;
        }

        PXR_NS::VtArray<float> times(count);
        PXR_NS::VtArray<T> keys(count2);

        // Destination capacities in floats: each element of keys holds sizeof(T)/sizeof(float)
        // floats.
        const size_t floatsPerValue = sizeof(T) / sizeof(float);
        readAccessorDataToFloat(gltf, sampler.input, times.data(), times.size());
        readAccessorDataToFloat(gltf,
                                sampler.output,
                                reinterpret_cast<float*>(keys.data()),
                                keys.size() * floatsPerValue);
        addTimeSamples(sampler.interpolation, times, keys, values);

        // Safe to access array elements since we validated count > 0
        minTime = std::min(minTime, times.front());
        maxTime = std::max(maxTime, times.back());
        return true;
    }
    return false;
}

void
importAnimationTracks(ImportGltfContext& ctx)
{
    size_t animationTrackCount = ctx.gltf->animations.size();
    ctx.usd->animationTracks.resize(animationTrackCount);

    for (size_t animationTrackIndex = 0; animationTrackIndex < animationTrackCount;
         animationTrackIndex++) {
        const tinygltf::Animation& animation = ctx.gltf->animations[animationTrackIndex];
        AnimationTrack& track = ctx.usd->animationTracks[animationTrackIndex];
        track.displayName = animation.name;
    }
}

void
importNodeAnimations(ImportGltfContext& ctx)
{
    for (size_t animationTrackIndex = 0; animationTrackIndex < ctx.usd->animationTracks.size();
         animationTrackIndex++) {
        const tinygltf::Animation& animation = ctx.gltf->animations[animationTrackIndex];
        AnimationTrack& track = ctx.usd->animationTracks[animationTrackIndex];

        for (const tinygltf::AnimationChannel& channel : animation.channels) {
            if (channel.sampler < 0 ||
                static_cast<size_t>(channel.sampler) >= animation.samplers.size()) {
                TF_WARN("Animation sampler index %d is out of bounds (max: %zu)",
                        channel.sampler,
                        animation.samplers.size());
                continue;
            }
            const tinygltf::AnimationSampler& sampler = animation.samplers[channel.sampler];
            auto nodeIt = ctx.nodeMap.find(channel.target_node);
            if (nodeIt == ctx.nodeMap.end()) {
                TF_WARN("Could not find USD node index for glTF node %d", channel.target_node);
                continue;
            }
            if (nodeIt->second < 0 ||
                static_cast<size_t>(nodeIt->second) >= ctx.usd->nodes.size()) {
                TF_WARN("USD node index %d out of bounds (length %zu)",
                        nodeIt->second,
                        ctx.usd->nodes.size());
                continue;
            }
            Node& node = ctx.usd->nodes[nodeIt->second];

            // Modify the existing nodeAnimation if we had one, or use a new one if not
            bool hadNodeAnimation = !node.animations.empty();
            NodeAnimation newAnimation;
            NodeAnimation& nodeAnimation =
              hadNodeAnimation ? node.animations[animationTrackIndex] : newAnimation;

            bool hasNodeAnimation = false;
            hasNodeAnimation |= importChannel(*ctx.gltf,
                                              channel,
                                              sampler,
                                              "translation",
                                              nodeAnimation.translations,
                                              track.minTime,
                                              track.maxTime);
            hasNodeAnimation |= importChannel(*ctx.gltf,
                                              channel,
                                              sampler,
                                              "rotation",
                                              nodeAnimation.rotations,
                                              track.minTime,
                                              track.maxTime);
            hasNodeAnimation |= importChannel(*ctx.gltf,
                                              channel,
                                              sampler,
                                              "scale",
                                              nodeAnimation.scales,
                                              track.minTime,
                                              track.maxTime);
            if (channel.target_path == "weights") {
                TF_WARN("Unsupported import of GLTF blend weight animation");
            }

            if (hasNodeAnimation) {
                track.hasTimepoints = true;
                ctx.usd->hasAnimations = true;

                // If we didn't have a node animation before, set it up now
                if (!hadNodeAnimation) {
                    node.animations.resize(ctx.usd->animationTracks.size());
                    node.animations[animationTrackIndex] = std::move(newAnimation);
                }
            }
        }
    }
}

void
importSkeletonAnimations(ImportGltfContext& ctx)
{
    if (ctx.gltf->skins.size() <= 0)
        return;

    // Compute the set of all skeleteon nodes that are animated
    std::unordered_set<int> animatedNodeSet;
    for (size_t animationTrackIndex = 0; animationTrackIndex < ctx.usd->animationTracks.size();
         animationTrackIndex++) {
        const tinygltf::Animation& animation = ctx.gltf->animations[animationTrackIndex];

        // Select those animated nodes that correspond to skeleton nodes
        for (const tinygltf::AnimationChannel& channel : animation.channels) {
            auto nodeIt = ctx.nodeMap.find(channel.target_node);
            if (nodeIt == ctx.nodeMap.end()) {
                TF_WARN("Could not find USD node index for glTF node %d", channel.target_node);
                continue;
            }
            if (nodeIt->second < 0 ||
                static_cast<size_t>(nodeIt->second) >= ctx.usd->nodes.size()) {
                TF_WARN("USD node index %d out of bounds (length %zu)",
                        nodeIt->second,
                        ctx.usd->nodes.size());
                continue;
            }
            if (!ctx.usd->nodes[nodeIt->second].isJoint) {
                if (channel.target_node < 0 ||
                    static_cast<size_t>(channel.target_node) >= ctx.gltf->nodes.size()) {
                    TF_WARN("Node index %d out of bounds (length %zu)",
                            channel.target_node,
                            ctx.gltf->nodes.size());
                } else {
                    const tinygltf::Node& node = ctx.gltf->nodes[channel.target_node];
                    TF_DEBUG_MSG(FILE_FORMAT_GLTF,
                                 "Found non skeleton node %d %s\n",
                                 channel.target_node,
                                 node.name.c_str());
                }
                continue;
            }
            animatedNodeSet.insert(channel.target_node);
        }
    }

    if (animatedNodeSet.empty()) {
        // We found no animated nodes - early out
        return;
    }

    // ctx.usd->skeletons was resized at the very start to match the size of ctx.gltf->skins,
    // but let's make sure it's still the same size.
    if (ctx.usd->skeletons.size() != ctx.gltf->skins.size()) {
        TF_CODING_ERROR("usd->skeletons size (%zu) does not match gltf->skins size (%zu)",
                        ctx.usd->skeletons.size(),
                        ctx.gltf->skins.size());
    }

    for (size_t skinIdx = 0; skinIdx < ctx.gltf->skins.size(); skinIdx++) {
        Skeleton& skeleton = ctx.usd->skeletons[skinIdx];

        // Determine the set of animated nodes affecting this skeleton
        std::vector<int> skelAnimNodes;
        for (int nodeIndex : ctx.skeletonNodes[skinIdx]) {
            if (animatedNodeSet.count(nodeIndex)) {
                skelAnimNodes.push_back(nodeIndex);
            }
        }

        if (skelAnimNodes.empty()) {
            // No animated nodes affecting this skeleton
            continue;
        }

        // This skeleton is animated by at lesat one animation track. Create SkeletonAnimations for
        // all tracks and poplulate them with the relevant animation data.
        skeleton.skeletonAnimations.resize(ctx.usd->animationTracks.size());
        skeleton.animatedJoints.resize(skelAnimNodes.size());
        for (size_t skelAnimIdx = 0; skelAnimIdx < skelAnimNodes.size(); skelAnimIdx++) {
            auto nameIt = ctx.skeletonNodeNames.find(skelAnimNodes[skelAnimIdx]);
            if (nameIt == ctx.skeletonNodeNames.end()) {
                TF_WARN("Could not find skeleton node name for glTF node %d",
                        skelAnimNodes[skelAnimIdx]);
                continue;
            }
            std::string name = nameIt->second;
            skeleton.animatedJoints[skelAnimIdx] = PXR_NS::TfToken(name);
        }

        for (size_t animationTrackIndex = 0; animationTrackIndex < ctx.usd->animationTracks.size();
             animationTrackIndex++) {
            const tinygltf::Animation& animation = ctx.gltf->animations[animationTrackIndex];
            AnimationTrack& track = ctx.usd->animationTracks[animationTrackIndex];
            SkeletonAnimation& skeletonAnimation = skeleton.skeletonAnimations[animationTrackIndex];

            // Build a definitive time scale by inserting time points from every times array.
            // TF_DEBUG_MSG(FILE_FORMAT_GLTF, "Assembling animation time");
            std::vector<float> definitiveTimes;
            for (int animNode : skelAnimNodes) {
                auto nodeIt = ctx.nodeMap.find(animNode);
                if (nodeIt == ctx.nodeMap.end()) {
                    TF_WARN("Could not find USD node index for glTF node %d", animNode);
                    continue;
                }
                if (nodeIt->second < 0 ||
                    static_cast<size_t>(nodeIt->second) >= ctx.usd->nodes.size()) {
                    TF_WARN("USD node index %d out of bounds (length %zu)",
                            nodeIt->second,
                            ctx.usd->nodes.size());
                    continue;
                }
                const Node& node = ctx.usd->nodes[nodeIt->second];
                if (animationTrackIndex < node.animations.size()) {
                    const NodeAnimation& nodeAnimation = node.animations[animationTrackIndex];
                    addToTimeMap(definitiveTimes, nodeAnimation.rotations.times);
                    addToTimeMap(definitiveTimes, nodeAnimation.translations.times);
                    addToTimeMap(definitiveTimes, nodeAnimation.scales.times);
                }
            }
            // TODO: when implementing weights animation, might be able to remove this guard
            if (definitiveTimes.size() <= 0) {
                TF_DEBUG_MSG(FILE_FORMAT_GLTF,
                             "Animation %lu %s has no times",
                             animationTrackIndex,
                             animation.name.c_str());
                continue;
            }
            track.hasTimepoints = true;
            ctx.usd->hasAnimations = true;
            track.minTime = std::min(track.minTime, definitiveTimes[0]);
            track.maxTime = std::max(track.maxTime, definitiveTimes[definitiveTimes.size() - 1]);

            // Interpolate animated values along the definitive time points
            // TF_DEBUG_MSG(FILE_FORMAT_GLTF, "Interpolating animation");
            std::vector<PXR_NS::VtArray<PXR_NS::GfQuatf>> definitiveRotations(
              skelAnimNodes.size(),
              PXR_NS::VtArray<PXR_NS::GfQuatf>(definitiveTimes.size(), PXR_NS::GfQuatf(0)));
            std::vector<PXR_NS::VtArray<PXR_NS::GfVec3f>> definitiveTranslations(
              skelAnimNodes.size(),
              PXR_NS::VtArray<PXR_NS::GfVec3f>(definitiveTimes.size(), PXR_NS::GfVec3f(0)));
            std::vector<PXR_NS::VtArray<PXR_NS::GfVec3f>> definitiveScales(
              skelAnimNodes.size(),
              PXR_NS::VtArray<PXR_NS::GfVec3f>(definitiveTimes.size(), PXR_NS::GfVec3f(1)));
            for (size_t skelAnimIdx = 0; skelAnimIdx < skelAnimNodes.size(); skelAnimIdx++) {
                int nodeIndex = skelAnimNodes[skelAnimIdx];
                auto nodeIt = ctx.nodeMap.find(nodeIndex);

                if (nodeIt == ctx.nodeMap.end()) {
                    TF_WARN("Could not find USD node index for glTF node %d", nodeIndex);
                    continue;
                }
                if (nodeIt->second < 0 ||
                    static_cast<size_t>(nodeIt->second) >= ctx.usd->nodes.size()) {
                    TF_WARN("USD node index %d out of bounds (length %zu)",
                            nodeIt->second,
                            ctx.usd->nodes.size());
                    continue;
                }
                const Node& n = ctx.usd->nodes[nodeIt->second];

                if (nodeIndex < 0 || static_cast<size_t>(nodeIndex) >= ctx.gltf->nodes.size()) {
                    TF_WARN("Node index %d out of bounds (length %zu)",
                            nodeIndex,
                            ctx.gltf->nodes.size());
                    continue;
                }
                const tinygltf::Node& node = ctx.gltf->nodes[nodeIndex];
                const NodeAnimation emptyNodeAnimation;
                const NodeAnimation& na = n.animations.size() > animationTrackIndex
                                            ? n.animations[animationTrackIndex]
                                            : emptyNodeAnimation;

                if (!na.rotations.values.empty()) {
                    interpolateData<PXR_NS::GfQuatf>(definitiveTimes,
                                                     na.rotations.times,
                                                     na.rotations.values,
                                                     definitiveRotations[skelAnimIdx]);
                } else {
                    PXR_NS::GfQuatf restRotation =
                      node.rotation.size()
                        ? PXR_NS::GfQuatf(
                            node.rotation[3], node.rotation[0], node.rotation[1], node.rotation[2])
                        : PXR_NS::GfQuatf(0);
                    definitiveRotations[skelAnimIdx].assign(definitiveTimes.size(), restRotation);
                }
                if (!na.translations.values.empty()) {
                    interpolateData<PXR_NS::GfVec3f>(definitiveTimes,
                                                     na.translations.times,
                                                     na.translations.values,
                                                     definitiveTranslations[skelAnimIdx]);
                } else {
                    PXR_NS::GfVec3f restTranslation = node.translation.size()
                                                        ? PXR_NS::GfVec3f(node.translation[0],
                                                                          node.translation[1],
                                                                          node.translation[2])
                                                        : PXR_NS::GfVec3f(0);
                    definitiveTranslations[skelAnimIdx].assign(definitiveTimes.size(),
                                                               restTranslation);
                }
                if (!na.scales.values.empty()) {
                    interpolateData<PXR_NS::GfVec3f>(definitiveTimes,
                                                     na.scales.times,
                                                     na.scales.values,
                                                     definitiveScales[skelAnimIdx]);
                } else {
                    PXR_NS::GfVec3f restScale =
                      node.scale.size()
                        ? PXR_NS::GfVec3f(node.scale[0], node.scale[1], node.scale[2])
                        : PXR_NS::GfVec3f(1);
                    definitiveScales[skelAnimIdx].assign(definitiveTimes.size(), restScale);
                }
            }

            skeletonAnimation.times.resize(definitiveTimes.size());
            skeletonAnimation.rotations.resize(
              definitiveTimes.size(), PXR_NS::VtArray<PXR_NS::GfQuatf>(skelAnimNodes.size()));
            skeletonAnimation.translations.resize(
              definitiveTimes.size(), PXR_NS::VtArray<PXR_NS::GfVec3f>(skelAnimNodes.size()));
            skeletonAnimation.scales.resize(definitiveTimes.size(),
                                            PXR_NS::VtArray<PXR_NS::GfVec3h>(skelAnimNodes.size()));
            for (size_t defTimeIdx = 0; defTimeIdx < definitiveTimes.size(); defTimeIdx++) {

                skeletonAnimation.times[defTimeIdx] = definitiveTimes[defTimeIdx];
                for (size_t skelAnimIdx = 0; skelAnimIdx < skelAnimNodes.size(); skelAnimIdx++) {

                    skeletonAnimation.rotations[defTimeIdx][skelAnimIdx] =
                      definitiveRotations[skelAnimIdx][defTimeIdx];

                    skeletonAnimation.translations[defTimeIdx][skelAnimIdx] =
                      PXR_NS::GfVec3f(definitiveTranslations[skelAnimIdx][defTimeIdx]);

                    skeletonAnimation.scales[defTimeIdx][skelAnimIdx] =
                      PXR_NS::GfVec3h(definitiveScales[skelAnimIdx][defTimeIdx]);
                }
            }
        }
    }
}

void
importLights(ImportGltfContext& ctx)
{
    for (size_t i = 0; i < ctx.gltf->lights.size(); ++i) {
        const tinygltf::Light& gltfLight = ctx.gltf->lights[i];

        // Add general light info

        auto [lightIndex, light] = ctx.usd->addLight();

        light.displayName = gltfLight.name;
        // KHR_lights_punctual defaults an omitted color to white
        light.color = GfVec3f(1.0f);
        if (gltfLight.color.size() >= 3) {
            light.color[0] = gltfLight.color[0];
            light.color[1] = gltfLight.color[1];
            light.color[2] = gltfLight.color[2];
        }

        // USD uses lights that emit based on their surface area, so will multiply the intensity
        // below based on the light type
        float intensity = gltfLight.intensity;

        // Add type-specific light info

        if (gltfLight.type == "directional") {
            light.type = LightType::Sun;

            // The light authors no angle, so it has the default one
            intensity /= distantLightSizeFactor(DEFAULT_DISTANT_LIGHT_ANGLE);

        } else if (gltfLight.type == "point" || gltfLight.type == "spot") {
            // A spot light emits like a point light inside its cone, so it is a sphere light
            // shaped by a cone
            light.type = LightType::Sphere;

            // Divide by the surface area of a sphere, 4 pi r^2
            intensity /= (4.0 * M_PI * DEFAULT_POINT_LIGHT_RADIUS * DEFAULT_POINT_LIGHT_RADIUS);
            intensity /= GLTF_POINT_LIGHT_INTENSITY_MULT;

            // glTF lights have no radius, so we use a default value
            light.radius = DEFAULT_POINT_LIGHT_RADIUS;

            if (gltfLight.type == "spot") {
                // The outer angle ends the falloff and the inner one starts it; the USD softness is
                // the fraction of the cone the falloff covers
                const double outer = std::clamp(gltfLight.spot.outerConeAngle, 1e-4, M_PI / 2.0);
                const double inner = std::clamp(gltfLight.spot.innerConeAngle, 0.0, outer);
                light.coneAngle = GfRadiansToDegrees(outer);
                light.coneFalloff = 1.0 - inner / outer;
            }
        }

        ctx.usd->lights[i].intensity = intensity;
    }
}

// Import neural graphics primitives from gltf
void
importNgpExtension(const tinygltf::Value& ngp, NgpData& ngpData)
{
    auto importUncompressedFloatArray =
      [&ngp](const char* name, PXR_NS::VtFloatArray& dst, std::size_t d1 = 0, std::size_t d2 = 0) {
          const auto& val = ngp.Get(name);
          if (val.Type() == tinygltf::STRING_TYPE) {
              std::vector<uint8_t> data;
              unpackBase64String(val.Get<std::string>(), false, data);
              std::size_t numFloats = data.size() / sizeof(float);

              if (d1 != 0 && d2 != 0) {
                  std::size_t expectedFloats = d1 * d2;
                  if (numFloats < expectedFloats) {
                      TF_WARN("NGP weight data '%s' has %zu floats, expected %zu (d1=%zu, d2=%zu). "
                              "Skipping.",
                              name,
                              numFloats,
                              expectedFloats,
                              d1,
                              d2);
                      return;
                  }
                  dst.resize(expectedFloats);
                  unpackMLPWeight(reinterpret_cast<const float*>(data.data()), dst.data(), d1, d2);
              } else {
                  if (numFloats == 0) {
                      TF_WARN("NGP field '%s' decoded to %zu bytes, not enough for a single "
                              "float. Skipping.",
                              name,
                              data.size());
                      return;
                  }
                  dst.resize(numFloats);
                  memcpy(dst.data(), data.data(), numFloats * sizeof(float));
              }
          }
      };

    importUncompressedFloatArray("spatial_mlp_l0_weight", ngpData.densityMlpLayer0Weight, 24, 32);
    importUncompressedFloatArray("spatial_mlp_l0_bias", ngpData.densityMlpLayer0Bias);
    importUncompressedFloatArray("spatial_mlp_l1_weight", ngpData.densityMlpLayer1Weight, 16, 24);
    importUncompressedFloatArray("spatial_mlp_l1_bias", ngpData.densityMlpLayer1Bias);
    importUncompressedFloatArray("vdep_mlp_l0_weight", ngpData.colorMlpLayer0Weight, 24, 36);
    importUncompressedFloatArray("vdep_mlp_l0_bias", ngpData.colorMlpLayer0Bias);
    importUncompressedFloatArray("vdep_mlp_l1_weight", ngpData.colorMlpLayer1Weight, 24, 24);
    importUncompressedFloatArray("vdep_mlp_l1_bias", ngpData.colorMlpLayer1Bias);
    importUncompressedFloatArray("vdep_mlp_l2_weight", ngpData.colorMlpLayer2Weight, 4, 24);
    importUncompressedFloatArray("vdep_mlp_l2_bias", ngpData.colorMlpLayer2Bias);

    const auto& densityGridVal = ngp.Get("density");
    const auto& densityGridValMax = ngp.Get("density_max");
    if (densityGridVal.Type() == tinygltf::STRING_TYPE &&
        densityGridValMax.Type() == tinygltf::REAL_TYPE) {
        float densityMax = static_cast<float>(densityGridValMax.Get<double>());
        std::vector<uint8_t> data;
        unpackBase64String(densityGridVal.Get<std::string>(), true, data);
        ngpData.densityGrid.resize(data.size());
        for (size_t i = 0; i < data.size(); ++i) {
            ngpData.densityGrid[i] = static_cast<float>(data[i]) * densityMax / 255.0f;
        }
    }

    const auto& distanceGridVal = ngp.Get("distance_grid");
    const auto& distanceGridValMax = ngp.Get("distance_max");
    if (distanceGridVal.Type() == tinygltf::STRING_TYPE &&
        distanceGridValMax.Type() == tinygltf::REAL_TYPE) {
        float distanceMax = static_cast<float>(distanceGridValMax.Get<double>());
        std::vector<uint8_t> data;
        unpackBase64String(distanceGridVal.Get<std::string>(), true, data);
        ngpData.distanceGrid.resize(data.size());
        for (size_t i = 0; i < data.size(); ++i) {
            float sqrtVal = static_cast<float>(data[i]) / 255.0f;
            ngpData.distanceGrid[i] = sqrtVal * sqrtVal * distanceMax;
        }
    }

    const auto& hashGridVal = ngp.Get("hash_grid");
    if (hashGridVal.Type() == tinygltf::STRING_TYPE) {
        std::vector<uint8_t> data;
        unpackBase64String(hashGridVal.Get<std::string>(), true, data);
        ngpData.hashGrid.resize(data.size() / sizeof(uint16_t));
        float16ToFloat32(reinterpret_cast<const uint16_t*>(data.data()),
                         ngpData.hashGrid.data(),
                         ngpData.hashGrid.size());
    }

    const auto& densityThresholdVal = ngp.Get("sigma_threshold");
    if (densityThresholdVal.Type() == tinygltf::REAL_TYPE) {
        ngpData.densityThreshold = static_cast<float>(densityThresholdVal.Get<double>());
    }

    const auto& hashGridResolutionVal = ngp.Get("hash_grid_res");
    if (hashGridResolutionVal.Type() == tinygltf::ARRAY_TYPE) {
        tinygltf::Value::Array resArray = hashGridResolutionVal.Get<tinygltf::Value::Array>();
        ngpData.hashGridResolution.resize(resArray.size());
        for (size_t i = 0; i < resArray.size(); ++i) {
            ngpData.hashGridResolution[i] = resArray[i].Get<int>();
        }
    }

    // GLTF data is Z-up, needs to be rotated to Y-up
    ngpData.hasTransform = true;
    ngpData.transform =
      GfMatrix4d(GfRotation(GfVec3d(1.0, 0.0, 0.0), -90.0), GfVec3d(0.0, 0.0, 0.0));
}

// We traverse the glTF nodes recursively from root to children and assign each node a usd index
// We maintain a mapping from the gltf node index to the usd node index in `nodeMap` for reference.
int
_traverseNodes(ImportGltfContext& ctx,
               std::vector<int>& skinnedNodes,
               int& curUsdIndex,
               int parentIndex,
               int nodeIndex,
               std::unordered_set<int>& traversedNodes)
{

    if (traversedNodes.count(nodeIndex) > 0) {
        TF_WARN("Node index %d is already traversed, skipping", nodeIndex);
        auto it = ctx.nodeMap.find(nodeIndex);
        if (it != ctx.nodeMap.end()) {
            return it->second;
        }
        TF_RUNTIME_ERROR("Could not find node index in nodeMap for node we should have processed.");
        return -1;
    }
    traversedNodes.insert(nodeIndex);

    // Get the next slot in the ctx.usd->nodes vector
    int usdNodeIndex = curUsdIndex;
    curUsdIndex++;

    if (usdNodeIndex < 0 || static_cast<size_t>(usdNodeIndex) >= ctx.usd->nodes.size()) {
        // You're trying to process a node that we haven't processed, but
        // we don't have any more space in the usd nodes vector?  That shouldn't happen.
        // This must be a malformed gltf file.  The number of usd nodes is set
        // in importNodes: "ctx.usd->nodes.resize(ctx.gltf->nodes.size());"
        TF_WARN("usdNodeIndex %d is out of bounds (max: %zu)", usdNodeIndex, ctx.usd->nodes.size());

        // We haven't processed this node, so we'll remove it from the traversedNodes set
        traversedNodes.erase(nodeIndex);

        // But we can't return a valid usdNodeIndex, so we return -1
        return -1;
    }

    // Validate the parentIndex
    int usdParentIndex = -1;
    if (parentIndex != -1) {
        auto it = ctx.nodeMap.find(parentIndex);
        if (it != ctx.nodeMap.end()) {
            usdParentIndex = it->second;
        }
    }

    if (nodeIndex < 0 || static_cast<size_t>(nodeIndex) >= ctx.gltf->nodes.size()) {
        TF_WARN("Node index %d is out of bounds (max: %zu)", nodeIndex, ctx.gltf->nodes.size());

        // There's a bad node index, but to preserve the mapping, we'll create a placeholder node
        Node& n = ctx.usd->nodes[usdNodeIndex];
        ctx.nodeMap[nodeIndex] = usdNodeIndex;
        ctx.parentMap[nodeIndex] = parentIndex;
        n.name = "bad_index_node_" + std::to_string(nodeIndex);
        n.displayName = "Bad Index Node " + std::to_string(nodeIndex);
        n.parent = usdParentIndex;
        return usdNodeIndex;
    }

    const tinygltf::Node& node = ctx.gltf->nodes[nodeIndex];

    Node& n = ctx.usd->nodes[usdNodeIndex];
    ctx.nodeMap[nodeIndex] = usdNodeIndex;
    ctx.parentMap[nodeIndex] = parentIndex;
    n.displayName = node.name;
    // Validate translation vector size before accessing elements
    if (node.translation.size() >= 3) {
        n.translation =
          PXR_NS::GfVec3d(node.translation[0], node.translation[1], node.translation[2]);
    } else if (!node.translation.empty()) {
        TF_WARN("Node '%s' has invalid translation size %zu (expected 3)",
                node.name.c_str(),
                node.translation.size());
        n.translation = PXR_NS::GfVec3d(0);
    } else {
        n.translation = PXR_NS::GfVec3d(0);
    }
    // Validate rotation vector size before accessing elements
    if (node.rotation.size() >= 4) {
        n.rotation =
          PXR_NS::GfQuatf(node.rotation[3], node.rotation[0], node.rotation[1], node.rotation[2]);
    } else if (!node.rotation.empty()) {
        TF_WARN("Node '%s' has invalid rotation size %zu (expected 4)",
                node.name.c_str(),
                node.rotation.size());
        n.rotation = PXR_NS::GfQuatf(0);
    } else {
        n.rotation = PXR_NS::GfQuatf(0);
    }
    // Validate scale vector size before accessing elements
    if (node.scale.size() >= 3) {
        n.scale = PXR_NS::GfVec3f(node.scale[0], node.scale[1], node.scale[2]);
    } else if (!node.scale.empty()) {
        TF_WARN("Node '%s' has invalid scale size %zu (expected 3)",
                node.name.c_str(),
                node.scale.size());
        n.scale = PXR_NS::GfVec3f(1);
    } else {
        n.scale = PXR_NS::GfVec3f(1);
    }
    // Validate matrix vector size before copying
    if (node.matrix.size() >= 16) {
        n.hasTransform = true;
        copyMatrix(node.matrix, n.transform);
    } else if (!node.matrix.empty()) {
        TF_WARN("Node '%s' has invalid matrix size %zu (expected 16)",
                node.name.c_str(),
                node.matrix.size());
    }
    // Validate camera index before use
    if (node.camera >= 0) {
        if (static_cast<size_t>(node.camera) >= ctx.gltf->cameras.size()) {
            TF_WARN("Node '%s' references invalid camera index %d (max: %zu)",
                    node.name.c_str(),
                    node.camera,
                    ctx.gltf->cameras.size() - 1);
        } else {
            n.camera = node.camera;
        }
    }
    // Validate light index before use
    if (node.light >= 0 && ctx.options->importLights) {
        if (static_cast<size_t>(node.light) >= ctx.gltf->lights.size()) {
            TF_WARN("Node '%s' references invalid light index %d (max: %zu)",
                    node.name.c_str(),
                    node.light,
                    ctx.gltf->lights.size() - 1);
        } else {
            n.light = node.light;
        }
    }

    n.parent = usdParentIndex;

    // Validate mesh index before accessing meshUseCount/meshes vectors
    if (node.mesh >= 0) {
        if (static_cast<size_t>(node.mesh) >= ctx.gltf->meshes.size()) {
            TF_WARN("Node '%s' references invalid mesh index %d (max: %zu)",
                    node.name.c_str(),
                    node.mesh,
                    ctx.gltf->meshes.size() - 1);
        } else {
            ctx.meshUseCount[node.mesh]++;
            // If the node has a skin, add the mesh to the root node of the skeleton held by the
            // skin.
            if (node.skin >= 0) {
                // Defer setting up relationships for skinned nodes until all nodes have been
                // traversed
                skinnedNodes.push_back(nodeIndex);
            } else {
                n.staticMeshes = ctx.meshes[node.mesh];
            }
        }
    }
    const auto ngp_iter = node.extensions.find(getNerfExtString());
    if (ngp_iter != node.extensions.end()) {
        const tinygltf::Value& ngp = ngp_iter->second;
        n.ngp = ctx.usd->ngps.size();
        ctx.usd->ngps.push_back(NgpData());
        importNgpExtension(ngp, ctx.usd->ngps[n.ngp]);
    }

    // Make sure we only traverse children that are valid
    std::vector<int> validChildren;
    for (int childIndex : node.children) {
        if (traversedNodes.count(childIndex) > 0) {
            continue; // No loops
        }
        if (childIndex < 0 || static_cast<size_t>(childIndex) >= ctx.gltf->nodes.size()) {
            continue; // No bad indices
        }

        validChildren.push_back(childIndex);
    }

    int rtnIndex;
    int validCount = 0;
    n.children.resize(validChildren.size());
    for (auto childIndex : validChildren) {
        rtnIndex =
          _traverseNodes(ctx, skinnedNodes, curUsdIndex, nodeIndex, childIndex, traversedNodes);
        if (rtnIndex >= 0) {
            n.children[validCount] = rtnIndex;
            validCount++;
        }
    }
    n.children.resize(validCount);
    return usdNodeIndex;
}

// The scale of a glTF node changes neither the view of its camera nor the emission of its light. USD
// applies the scale, so the camera or light prim gets the inverse of its node's world scale. Nodes
// can share a camera or a light, so each scaled node gets a copy.
void
cancelCameraAndLightNodeScale(ImportGltfContext& ctx)
{
    for (Node& node : ctx.usd->nodes) {
        if (node.camera < 0 && node.light < 0) {
            continue;
        }
        GfMatrix4d world(1);
        for (int i = &node - ctx.usd->nodes.data(); i >= 0; i = ctx.usd->nodes[i].parent) {
            const Node& n = ctx.usd->nodes[i];
            const GfQuatf rotation = n.rotation == GfQuatf(0) ? GfQuatf(1) : n.rotation;
            world *= n.transform * GfMatrix4d().SetScale(GfVec3d(n.scale)) *
                     GfMatrix4d().SetRotate(rotation) * GfMatrix4d().SetTranslate(n.translation);
        }
        GfVec3f scale(1);
        for (int axis = 0; axis < 3; axis++) {
            const double length = world.GetRow3(axis).GetLength();
            if (length > 0) {
                scale[axis] = 1 / length;
            }
        }
        if (GfIsClose(scale, GfVec3f(1), 1e-5)) {
            continue;
        }
        if (node.camera >= 0) {
            Camera camera = ctx.usd->cameras[node.camera];
            camera.scale = scale;
            node.camera = ctx.usd->cameras.size();
            ctx.usd->cameras.push_back(camera);
        }
        if (node.light >= 0) {
            Light light = ctx.usd->lights[node.light];
            light.scale = scale;
            node.light = ctx.usd->lights.size();
            ctx.usd->lights.push_back(light);
        }
    }
}

// The glTF nodes above a node, starting with its parent
std::vector<int>
getAncestors(const ImportGltfContext& ctx, int nodeIndex)
{
    std::vector<int> ancestors;
    auto it = ctx.parentMap.find(nodeIndex);
    while (it != ctx.parentMap.end() && it->second >= 0) {
        ancestors.push_back(it->second);
        it = ctx.parentMap.find(it->second);
    }
    return ancestors;
}

// The deepest glTF node above all joints of a skin, or -1. A skeleton below it gets the transforms
// and the animations of the nodes above. The skeleton property of a skin is only a hint, and glTF
// ignores the transform of the node with the skinned mesh.
int
getSkeletonParent(const ImportGltfContext& ctx, const tinygltf::Skin& skin)
{
    std::unordered_map<int, size_t> jointCounts; // the number of joints below each node
    for (int joint : skin.joints) {
        for (int ancestor : getAncestors(ctx, joint)) {
            jointCounts[ancestor]++;
        }
    }
    for (int ancestor : getAncestors(ctx, skin.joints.empty() ? -1 : skin.joints[0])) {
        if (jointCounts[ancestor] == skin.joints.size()) {
            return ancestor;
        }
    }
    return -1;
}

// The glTF nodes for the joints of a skeleton: the joints of the skin and the nodes between them
// and the parent of the skeleton, as only joints can transform joints in UsdSkel. It also needs
// parents before their children, which glTF does not ask for.
std::vector<int>
getSkeletonNodes(const ImportGltfContext& ctx, const tinygltf::Skin& skin, int skeletonParent)
{
    std::vector<int> nodes;
    std::unordered_set<int> addedNodes;
    for (int joint : skin.joints) {
        std::vector<int> newNodes;
        if (addedNodes.insert(joint).second) {
            newNodes.push_back(joint);
            for (int ancestor : getAncestors(ctx, joint)) {
                if (ancestor == skeletonParent || !addedNodes.insert(ancestor).second) {
                    break;
                }
                newNodes.push_back(ancestor);
            }
        }
        nodes.insert(nodes.end(), newNodes.rbegin(), newNodes.rend());
    }
    return nodes;
}

// Returns the mesh for a skeleton whose joints have the given indices for the joints of the skin.
// This is the mesh itself, or a copy if its joint indices change, as other skins can use it too.
int
addSkinnedMesh(ImportGltfContext& ctx, int meshIndex, const std::vector<int>& skeletonJoints)
{
    bool sameJoints = true;
    for (size_t i = 0; i < skeletonJoints.size(); i++) {
        sameJoints &= skeletonJoints[i] == static_cast<int>(i);
    }
    if (sameJoints) {
        return meshIndex;
    }
    Mesh mesh = ctx.usd->meshes[meshIndex];
    for (int& joint : mesh.joints) {
        if (joint >= 0 && static_cast<size_t>(joint) < skeletonJoints.size()) {
            joint = skeletonJoints[joint];
        }
    }
    ctx.usd->meshes.push_back(std::move(mesh));
    return static_cast<int>(ctx.usd->meshes.size()) - 1;
}

// Import nodes from tinygltf Model to UsdData. We traverse the glTF nodes recursively
// For nodes with mesh and skin, we add the mesh to the root node of the skeleton held by the skin.
bool
importNodes(ImportGltfContext& ctx)
{
    TF_DEBUG_MSG(FILE_FORMAT_GLTF, "importNodes: %zu nodes to process\n", ctx.gltf->nodes.size());
    if (ctx.gltf->nodes.size() <= 0) {
        TF_WARN("No nodes in gltf");
        return false;
    }

    int curUsdIndex = 0;
    int numNodes = ctx.gltf->nodes.size();
    TF_DEBUG_MSG(FILE_FORMAT_GLTF, "Resizing USD nodes array to %d\n", numNodes);
    ctx.usd->nodes.resize(numNodes); // stores USD nodes in order of traversal
    TF_DEBUG_MSG(FILE_FORMAT_GLTF, "Starting node traversal...\n");

    // Stores gltf nodeIndex
    std::vector<int> skinnedNodes;

    // We do not preserve the original names of scenes we import, since scenes aren't preserved
    // when we import to USD from glTF, and since we won't export multiple scenes back to glTF.
    // When the file names the scene to show at load time, only that scene is imported.
    const int defaultScene = ctx.gltf->defaultScene;
    const bool hasDefaultScene =
      defaultScene >= 0 && static_cast<size_t>(defaultScene) < ctx.gltf->scenes.size();
    int rtnIndex;
    std::unordered_set<int> traversedNodes;
    for (size_t sceneIndex = 0; sceneIndex < ctx.gltf->scenes.size(); sceneIndex++) {
        if (hasDefaultScene && static_cast<int>(sceneIndex) != defaultScene) {
            continue;
        }
        const tinygltf::Scene& scene = ctx.gltf->scenes[sceneIndex];
        for (int rootNodeIndex : scene.nodes) {
            rtnIndex =
              _traverseNodes(ctx, skinnedNodes, curUsdIndex, -1, rootNodeIndex, traversedNodes);
            if (rtnIndex >= 0) {
                ctx.usd->rootNodes.push_back(rtnIndex);
            }
        }
    }

    cancelCameraAndLightNodeScale(ctx);

    // Choose the joints of the skeletons, now that the traversal is done
    for (size_t skinIndex = 0; skinIndex < ctx.gltf->skins.size(); skinIndex++) {
        const tinygltf::Skin& skin = ctx.gltf->skins[skinIndex];
        const int skeletonParent = getSkeletonParent(ctx, skin);
        if (skeletonParent >= 0) {
            ctx.usd->skeletons[skinIndex].parent = ctx.nodeMap.at(skeletonParent);
        }
        ctx.skeletonNodes[skinIndex] = getSkeletonNodes(ctx, skin, skeletonParent);
        std::unordered_map<int, int> jointIndices;
        for (int skeletonNode : ctx.skeletonNodes[skinIndex]) {
            jointIndices.emplace(skeletonNode, static_cast<int>(jointIndices.size()));
        }
        for (int joint : skin.joints) {
            ctx.skeletonJoints[skinIndex].push_back(jointIndices.at(joint));
        }
    }

    // Set up relationships for skinned nodes
    std::set<std::pair<int, int>> skinnedMeshes;
    for (int nodeIndex : skinnedNodes) {
        // These nodeIndices are valid, we only pushed back ones we could find in the gltf->nodes
        const tinygltf::Node& node = ctx.gltf->nodes[nodeIndex];

        if (node.skin < 0 || static_cast<size_t>(node.skin) >= ctx.gltf->skins.size()) {
            TF_WARN("Skin index %d is out of bounds (max: %zu)", node.skin, ctx.gltf->skins.size());
            continue;
        }
        if (node.mesh < 0 || static_cast<size_t>(node.mesh) >= ctx.meshes.size()) {
            TF_WARN("Mesh index %d is out of bounds (max: %zu)", node.mesh, ctx.meshes.size());
            continue;
        }

        // ctx.usd->skeletons was resized at the very start to match the size of ctx.gltf->skins
        // and we've validated the skin index above, so we can safely access it here.
        Skeleton& skeleton = ctx.usd->skeletons[node.skin];

        if (skinnedMeshes.insert({ node.skin, node.mesh }).second) {
            const std::vector<int>& joints = ctx.skeletonJoints[node.skin];
            for (int m : ctx.meshes[node.mesh]) {
                skeleton.meshSkinningTargets.push_back(addSkinnedMesh(ctx, m, joints));
            }
        }
    }

    return true;
}

void
checkMeshInstancing(ImportGltfContext& ctx)
{
    // Visit all meshes and check if they are used by more than one node and if so mark them as
    // instanceable
    for (size_t meshIdx = 0; meshIdx < ctx.meshUseCount.size(); ++meshIdx) {
        int useCount = ctx.meshUseCount[meshIdx];
        if (useCount > 1) {
            const std::vector<int>& meshPrimitiveIndices = ctx.meshes[meshIdx];
            for (int primitiveIdx : meshPrimitiveIndices) {
                if (primitiveIdx < 0 ||
                    static_cast<size_t>(primitiveIdx) >= ctx.usd->meshes.size()) {
                    TF_WARN("Primitive index %d is out of bounds (max: %zu)",
                            primitiveIdx,
                            ctx.usd->meshes.size());
                    continue;
                }
                // Points and curves cannot be written as instances, so each use gets its own
                if (!ctx.usd->meshes[primitiveIdx].asPoints &&
                    !ctx.usd->meshes[primitiveIdx].asCurves) {
                    ctx.usd->meshes[primitiveIdx].instanceable = true;
                }
            }
        }

        if (useCount == 0) {
            // ctx.meshUseCount is resized to match the size of ctx.gltf->meshes
            const tinygltf::Mesh& gmesh = ctx.gltf->meshes[meshIdx];
            TF_WARN("Mesh %zu (%s) appears to be unused", meshIdx, gmesh.name.c_str());
        }
    }
}

static const std::set<std::string> supportedExtension = {
    // Ratified extensions
    "KHR_draco_mesh_compression",
    "KHR_lights_punctual",
    "KHR_materials_anisotropy",
    "KHR_materials_clearcoat",
    "KHR_materials_dispersion",
    "KHR_materials_emissive_strength",
    "KHR_materials_ior",
    "KHR_materials_iridescence",
    "KHR_materials_sheen",
    "KHR_materials_specular",
    "KHR_materials_transmission",
    "KHR_materials_unlit",
    "KHR_materials_variants",
    "KHR_materials_volume",
    "KHR_mesh_quantization",
    "KHR_texture_basisu",
    "KHR_texture_transform",
    // "KHR_xmp_json_ld",
    // "EXT_mesh_gpu_instancing",
    // "EXT_meshopt_compression",
    "EXT_texture_webp",

    // Vendor extensions
    "ADOBE_materials_clearcoat_specular",
    "ADOBE_materials_clearcoat_tint",
    "EXT_materials_specular_edge_color",
    getNerfExtString(),

    // Archived extensions
    "KHR_materials_pbrSpecularGlossiness",

    // In-development extensions
    "KHR_materials_diffuse_transmission",
    "KHR_materials_scatter",
    "KHR_materials_volume_scatter",
    "KHR_materials_coat",
    "KHR_materials_fuzz",
    "KHR_materials_diffuse_roughness",

    // Deprecated in-progress extensions
    "KHR_materials_subsurface", // previous incarnation of KHR_materials_volume_scatter
    "KHR_materials_sss"         // previous name of KHR_materials_subsurface
};

void
checkExtensions(const std::vector<std::string>& extensionsUsed,
                const std::vector<std::string>& extensionsRequired)
{
    std::set<std::string> unsupportedExtensions;

    if (!extensionsUsed.empty()) {
        TF_DEBUG_MSG(FILE_FORMAT_GLTF, "GTLF extensions used:\n");
    }
    for (const std::string& ext : extensionsUsed) {
        TF_DEBUG_MSG(FILE_FORMAT_GLTF, "  %s\n", ext.c_str());
        if (supportedExtension.count(ext) == 0) {
            unsupportedExtensions.insert(ext);
        }
    }
    for (const std::string& ext : extensionsRequired) {
        if (supportedExtension.count(ext) == 0) {
            unsupportedExtensions.insert(ext);
        }
    }

    if (!unsupportedExtensions.empty()) {
        std::ostringstream ss;
        ss << "Asset uses unsupported glTF extensions:\n";
        for (const std::string& ext : unsupportedExtensions) {
            ss << "  " << ext << "\n";
        }
        std::string warningMsg = ss.str();
        TF_WARN(warningMsg);
    }
}

bool
importGltf(const ImportGltfOptions& options,
           tinygltf::Model& model,
           UsdData& usd,
           const std::string& filename,
           std::unordered_map<int, int>* textureImages)
{
    checkExtensions(model.extensionsUsed, model.extensionsRequired);

    ImportGltfContext ctx;
    ctx.options = &options;

    // Add filename of imported file and any paths to external buffers
    // to the list of filenames which will be used as metadata
    std::string baseName = TfGetBaseName(filename);
    ctx.filenames.push_back(baseName);
    for (auto buffer : model.buffers) {
        // Filter out uris which are data references (ie the uri starts with "data:")
        if (!buffer.uri.empty() && buffer.uri.compare(0, 5, "data:", 5) != 0) {
            ctx.filenames.push_back(buffer.uri);
        }
    }

    ctx.usd = &usd;
    ctx.gltf = &model;
    usd.doc = "gltf2usd";
    usd.upAxis = UsdGeomTokens->y;
    usd.metersPerUnit = 1.0;

    // glTF defines time in seconds
    usd.timeCodesPerSecond = 1.0;

    if (!importMetadata(ctx)) {
        return false;
    }
    importCameras(ctx);

    if (options.importMaterials) {
        if (!importMaterials(ctx)) {
            return false;
        }
        TF_DEBUG_MSG(FILE_FORMAT_GLTF, "Materials import completed successfully\n");
    }
    if (options.importLights) {
        TF_DEBUG_MSG(FILE_FORMAT_GLTF, "Starting lights import...\n");
        importLights(ctx);
        TF_DEBUG_MSG(FILE_FORMAT_GLTF, "Lights import completed\n");
    }
    if (options.importGeometry) {
        TF_DEBUG_MSG(FILE_FORMAT_GLTF, "Starting meshes import...\n");
        importMeshes(ctx);
        TF_DEBUG_MSG(FILE_FORMAT_GLTF, "Meshes import completed\n");
        // Resize the skeletons array before importing nodes, to allow skinning targets to be
        // added during importNodes
        ctx.usd->skeletons.resize(ctx.gltf->skins.size());
        ctx.skeletonNodes.resize(ctx.gltf->skins.size());
        ctx.skeletonJoints.resize(ctx.gltf->skins.size());
        TF_DEBUG_MSG(FILE_FORMAT_GLTF, "Starting nodes import...\n");
        importNodes(ctx);
        TF_DEBUG_MSG(FILE_FORMAT_GLTF, "Starting skeletons import...\n");
        importSkeletons(ctx);
        TF_DEBUG_MSG(FILE_FORMAT_GLTF, "Starting animation tracks import...\n");
        importAnimationTracks(ctx);
        TF_DEBUG_MSG(FILE_FORMAT_GLTF, "Starting node animations import...\n");
        importNodeAnimations(ctx);
        TF_DEBUG_MSG(FILE_FORMAT_GLTF, "Starting skeleton animations import...\n");
        importSkeletonAnimations(ctx);
        TF_DEBUG_MSG(FILE_FORMAT_GLTF, "Starting mesh instancing check...\n");
        checkMeshInstancing(ctx);
    }

    usd.metadata.SetValueAtPath("filenames", VtValue(ctx.filenames));
    if (textureImages) {
        *textureImages = ctx.imageMap;
    }
    return true;
}
}
