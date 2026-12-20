/*
Copyright 2026 Adobe. All rights reserved.
This file is licensed to you under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License. You may obtain a copy
of the License at http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software distributed under
the License is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR REPRESENTATIONS
OF ANY KIND, either express or implied. See the License for the specific language
governing permissions and limitations under the License.
*/
#include "gltfMaterialX.h"
#include "debugCodes.h"
#include "gltfImport.h"

#include <fileformatutils/common.h>
#include <fileformatutils/layerWriteShared.h>
#include <fileformatutils/sdfMaterialUtils.h>
#include <fileformatutils/sdfUtils.h>

#include <pxr/base/gf/vec2f.h>
#include <pxr/base/gf/vec3f.h>
#include <pxr/base/gf/vec4f.h>
#include <pxr/usd/sdf/assetPath.h>
#include <pxr/usd/sdf/schema.h>
#include <pxr/usd/usdShade/tokens.h>

#include <algorithm>
#include <array>

using namespace PXR_NS;

namespace adobe::usd {

namespace {

const TfToken gltfPbrToken("GltfPbr");

// The material extensions that map to gltf_pbr inputs. Others are reported and ignored.
const std::array<const char*, 11> mappedExtensions = {
    "KHR_materials_anisotropy",   "KHR_materials_clearcoat",
    "KHR_materials_dispersion",   "KHR_materials_emissive_strength",
    "KHR_materials_ior",          "KHR_materials_iridescence",
    "KHR_materials_sheen",        "KHR_materials_specular",
    "KHR_materials_transmission", "KHR_materials_unlit",
    "KHR_materials_volume",
};

// A texture of a glTF material, from a core texture info or from the texture object of an
// extension, with its KHR_texture_transform.
struct TextureRef
{
    int index = -1;
    int texCoord = 0;
    GfVec2f offset{ 0.0f };
    float rotation = 0.0f; // degrees
    GfVec2f scale{ 1.0f };
    float normalScale = 1.0f;
};

double
readNumber(const tinygltf::Value& object, const char* key, double fallback)
{
    double value = fallback;
    if (object.IsObject()) {
        readDoubleValue(object.Get(key), value);
    }
    return value;
}

GfVec2f
readVec2(const tinygltf::Value& object, const char* key, const GfVec2f& fallback)
{
    const tinygltf::Value& value = object.Get(key);
    if (!value.IsArray() || value.ArrayLen() != 2 || !value.Get(0).IsNumber() ||
        !value.Get(1).IsNumber()) {
        return fallback;
    }
    return GfVec2f(value.Get(0).GetNumberAsDouble(), value.Get(1).GetNumberAsDouble());
}

GfVec3f
readVec3(const tinygltf::Value& object, const char* key, const GfVec3f& fallback)
{
    const tinygltf::Value& value = object.Get(key);
    if (!value.IsArray() || value.ArrayLen() != 3) {
        return fallback;
    }
    GfVec3f result = fallback;
    for (int i = 0; i < 3; ++i) {
        if (value.Get(i).IsNumber()) {
            result[i] = value.Get(i).GetNumberAsDouble();
        }
    }
    return result;
}

TextureRef
textureRef(int index, int texCoord, const tinygltf::ExtensionMap& extensions)
{
    TextureRef ref;
    ref.index = index;
    ref.texCoord = texCoord;
    auto it = extensions.find("KHR_texture_transform");
    if (it != extensions.end() && it->second.IsObject()) {
        // The values stay in glTF's convention: the gltf_image nodes expect the V-flipped texture
        // coordinates the importer writes and apply the transform about the pivot (0, 1), the glTF
        // texture origin in those coordinates.
        const tinygltf::Value& transform = it->second;
        ref.offset = readVec2(transform, "offset", ref.offset);
        ref.scale = readVec2(transform, "scale", ref.scale);
        ref.rotation = readNumber(transform, "rotation", 0.0) * rad2deg;
        if (transform.Get("texCoord").IsInt()) {
            ref.texCoord = transform.Get("texCoord").GetNumberAsInt();
        }
    }
    return ref;
}

TextureRef
textureRef(const tinygltf::TextureInfo& info)
{
    return textureRef(info.index, info.texCoord, info.extensions);
}

// The texture object named key of an extension, e.g. "clearcoatTexture".
TextureRef
textureRef(const tinygltf::Value& extension, const char* key)
{
    tinygltf::TextureInfo info;
    if (!readTextureInfo(extension.Get(key), info)) {
        return TextureRef();
    }
    TextureRef ref = textureRef(info);
    ref.normalScale = readNumber(extension.Get(key), "scale", 1.0);
    return ref;
}

std::string
toAddressMode(int wrap)
{
    switch (wrap) {
        case TINYGLTF_TEXTURE_WRAP_CLAMP_TO_EDGE:
            return "clamp";
        case TINYGLTF_TEXTURE_WRAP_MIRRORED_REPEAT:
            return "mirror";
        default:
            return "periodic";
    }
}

// Writes the nodes of one material below a NodeGraph of the material prim.
class GltfPbrNetwork
{
public:
    GltfPbrNetwork(const tinygltf::Model& gltf,
                   const UsdData& usd,
                   const std::unordered_map<int, int>& textureImages,
                   const std::string& srcAssetFilename,
                   SdfAbstractData* sdfData,
                   const SdfPath& materialPath,
                   const std::string& materialName)
      : _gltf(gltf)
      , _usd(usd)
      , _textureImages(textureImages)
      , _srcAssetFilename(srcAssetFilename)
      , _sdfData(sdfData)
      , _materialName(materialName)
    {
        _parentPath =
          createPrimSpec(sdfData, materialPath, gltfPbrToken, UsdShadeTokens->NodeGraph);
        _surfaceOutput =
          createNode(gltfPbrToken, "ND_gltf_pbr_surfaceshader", SdfValueTypeNames->Token);
        _surfacePath = _surfaceOutput.GetPrimPath();
    }

    const SdfPath& surfaceOutput() const { return _surfaceOutput; }

    SdfAbstractData* sdfData() const { return _sdfData; }

    // Creates a shader with one output and returns the output path
    SdfPath createNode(const TfToken& name,
                       const char* shaderId,
                       const SdfValueTypeName& outputType,
                       const char* outputName = "out")
    {
        SdfPath shaderPath = createShaderPrimSpec(_sdfData, _parentPath, name, TfToken(shaderId));
        return createShaderOutput(_sdfData, shaderPath, outputName, outputType);
    }

    void setValue(const SdfPath& shaderPath,
                  const std::string& input,
                  const VtValue& value,
                  const SdfValueTypeName& type)
    {
        SdfPath inputPath = createShaderInput(_sdfData, shaderPath, input, type);
        setAttributeDefaultValue(_sdfData, inputPath, value, type);
    }

    void connect(const SdfPath& shaderPath,
                 const std::string& input,
                 const SdfValueTypeName& type,
                 const SdfPath& source)
    {
        createShaderInput(_sdfData, shaderPath, input, type, source);
    }

    void setSurfaceValue(const std::string& input,
                         const VtValue& value,
                         const SdfValueTypeName& type)
    {
        setValue(_surfacePath, input, value, type);
    }

    void connectSurface(const std::string& input,
                        const SdfValueTypeName& type,
                        const SdfPath& source)
    {
        connect(_surfacePath, input, type, source);
    }

    // The output of a gltf_image lookup named name, of type color3, color4 or vector3, scaled by
    // factor unless it is empty (the vector3 variant has no factor input). Returns an empty path if
    // the texture has no imported image.
    SdfPath image(const TextureRef& ref,
                  const std::string& name,
                  const std::string& type,
                  const VtValue& factor,
                  bool isColor)
    {
        const SdfValueTypeName valueType = type == "color3"   ? SdfValueTypeNames->Color3f
                                           : type == "color4" ? SdfValueTypeNames->Color4f
                                                              : SdfValueTypeNames->Float3;
        const std::string shaderId = "ND_gltf_image_" + type + "_" + type + "_1_0";
        SdfPath output = textureNode(ref, name, shaderId.c_str(), valueType, "out", isColor);
        if (!output.IsEmpty() && !factor.IsEmpty()) {
            setValue(output.GetPrimPath(), "factor", factor, valueType);
        }
        return output;
    }

    // Creates a texture node reading ref, with the file, texture coordinates, texture transform
    // and sampler inputs shared by the glTF texture nodes, and returns the path of its output.
    // Returns an empty path if the texture has no imported image.
    SdfPath textureNode(const TextureRef& ref,
                        const std::string& name,
                        const char* shaderId,
                        const SdfValueTypeName& outputType,
                        const char* outputName,
                        bool isColor)
    {
        if (ref.index < 0) {
            return SdfPath();
        }
        auto it = _textureImages.find(ref.index);
        if (it == _textureImages.end() || it->second < 0 ||
            static_cast<size_t>(it->second) >= _usd.images.size()) {
            TF_WARN("Material '%s': texture %d has no image and is ignored for %s",
                    _materialName.c_str(),
                    ref.index,
                    name.c_str());
            return SdfPath();
        }

        SdfPath output = createNode(TfToken(name), shaderId, outputType, outputName);
        SdfPath shaderPath = output.GetPrimPath();

        const std::string texturePath =
          createTexturePath(_srcAssetFilename, _usd.images[it->second].uri);
        SdfPath fileInput =
          createShaderInput(_sdfData, shaderPath, "file", SdfValueTypeNames->Asset);
        setAttributeDefaultValue(
          _sdfData, fileInput, VtValue(SdfAssetPath(texturePath)), SdfValueTypeNames->Asset);
        // Explicit raw metadata prevents a data image from inheriting an sRGB interpretation.
        setAttributeMetadata(_sdfData,
                             fileInput,
                             SdfFieldKeys->ColorSpace,
                             VtValue(isColor ? MtlXTokens->srgb_texture : AdobeTokens->raw));

        connect(shaderPath, "texcoord", SdfValueTypeNames->Float2, texcoordReader(ref.texCoord));
        if (ref.offset != GfVec2f(0.0f) || ref.scale != GfVec2f(1.0f) || ref.rotation != 0.0f) {
            // KHR_texture_transform applies the scale first, then the rotation and the offset,
            // which is the operation order 0 of the gltf_image place2d. The color4 gltf_image
            // defaults to the order 1, so the order is always authored.
            setValue(shaderPath, "offset", VtValue(ref.offset), SdfValueTypeNames->Float2);
            setValue(shaderPath, "rotate", VtValue(ref.rotation), SdfValueTypeNames->Float);
            setValue(shaderPath, "scale", VtValue(ref.scale), SdfValueTypeNames->Float2);
            setValue(shaderPath, "operationorder", VtValue(0), SdfValueTypeNames->Int);
        }
        setSampler(shaderPath, _gltf.textures[ref.index]);
        return output;
    }

    // Sets a float input to factor times one channel of a texture, or to factor alone.
    void floatInput(const std::string& input, double factor, const TextureRef& ref, int channel)
    {
        const float value = static_cast<float>(factor);
        // The vector3 gltf_image has no factor input, so the factor is a multiply node.
        SdfPath lookup =
          image(ref, input + "_image", channel == 3 ? "color4" : "vector3", VtValue(), false);
        if (lookup.IsEmpty()) {
            setSurfaceValue(input, VtValue(value), SdfValueTypeNames->Float);
            return;
        }
        SdfPath result = extract(lookup, input + "_channel", channel);
        if (value != 1.0f) {
            SdfPath scaled =
              createNode(TfToken(input + "_factor"), "ND_multiply_float", SdfValueTypeNames->Float);
            connect(scaled.GetPrimPath(), "in1", SdfValueTypeNames->Float, result);
            setValue(scaled.GetPrimPath(), "in2", VtValue(value), SdfValueTypeNames->Float);
            result = scaled;
        }
        connectSurface(input, SdfValueTypeNames->Float, result);
    }

    // Sets a color input to factor times an sRGB texture, or to factor alone.
    void colorInput(const std::string& input, const GfVec3f& factor, const TextureRef& ref)
    {
        SdfPath lookup = image(ref,
                               input + "_image",
                               "color3",
                               factor == GfVec3f(1.0f) ? VtValue() : VtValue(factor),
                               true);
        if (lookup.IsEmpty()) {
            setSurfaceValue(input, VtValue(factor), SdfValueTypeNames->Color3f);
            return;
        }
        connectSurface(input, SdfValueTypeNames->Color3f, lookup);
    }

    // Connects a normal input to a tangent-space normal map.
    void normalInput(const std::string& input, const TextureRef& ref)
    {
        SdfPath lookup = image(ref, input + "_image", "vector3", VtValue(), false);
        if (lookup.IsEmpty()) {
            return;
        }
        SdfPath normal = createNode(
          TfToken(input + "_normalmap"), "ND_normalmap_float", SdfValueTypeNames->Float3);
        connect(normal.GetPrimPath(), "in", SdfValueTypeNames->Float3, lookup);
        if (ref.normalScale != 1.0f) {
            setValue(
              normal.GetPrimPath(), "scale", VtValue(ref.normalScale), SdfValueTypeNames->Float);
        }
        connectSurface(input, SdfValueTypeNames->Float3, normal);
    }

    // source, or value when source is empty, times a primvar read with a geompropvalue node whose
    // default of 1 leaves the input unchanged on meshes without the primvar
    SdfPath multiplyByPrimvar(const std::string& input,
                              const std::string& primvar,
                              bool isFloat,
                              const SdfPath& source,
                              const VtValue& value)
    {
        const SdfValueTypeName type =
          isFloat ? SdfValueTypeNames->Float : SdfValueTypeNames->Color3f;
        SdfPath reader = createNode(TfToken(primvar + "_reader"),
                                    isFloat ? "ND_geompropvalue_float" : "ND_geompropvalue_color3",
                                    type);
        setValue(reader.GetPrimPath(), "geomprop", VtValue(primvar), SdfValueTypeNames->String);
        setValue(
          reader.GetPrimPath(), "default", isFloat ? VtValue(1.0f) : VtValue(GfVec3f(1.0f)), type);
        SdfPath product = createNode(TfToken(input + "_times_" + primvar),
                                     isFloat ? "ND_multiply_float" : "ND_multiply_color3",
                                     type);
        if (source.IsEmpty()) {
            setValue(product.GetPrimPath(), "in1", value, type);
        } else {
            connect(product.GetPrimPath(), "in1", type, source);
        }
        connect(product.GetPrimPath(), "in2", type, reader);
        return product;
    }

    // One channel of a color4 or vector3 lookup
    SdfPath extract(const SdfPath& lookup, const std::string& name, int channel)
    {
        const bool alpha = channel == 3;
        SdfPath output = createNode(TfToken(name),
                                    alpha ? "ND_extract_color4" : "ND_extract_vector3",
                                    SdfValueTypeNames->Float);
        connect(output.GetPrimPath(),
                "in",
                alpha ? SdfValueTypeNames->Color4f : SdfValueTypeNames->Float3,
                lookup);
        setValue(output.GetPrimPath(), "index", VtValue(channel), SdfValueTypeNames->Int);
        return output;
    }

private:
    // The reader of the texture coordinate set, shared by the lookups of the material
    SdfPath texcoordReader(int texCoord)
    {
        if (texCoord < 0) {
            texCoord = 0;
        }
        auto it = _texcoordReaders.find(texCoord);
        if (it != _texcoordReaders.end()) {
            return it->second;
        }
        SdfPath output = createNode(getSTTexCoordReaderToken(texCoord),
                                    "ND_geompropvalue_vector2",
                                    SdfValueTypeNames->Float2);
        setValue(output.GetPrimPath(),
                 "geomprop",
                 VtValue(getSTPrimvarAttrToken(texCoord).GetString()),
                 SdfValueTypeNames->String);
        _texcoordReaders[texCoord] = output;
        return output;
    }

    void setSampler(const SdfPath& shaderPath, const tinygltf::Texture& texture)
    {
        if (texture.sampler < 0 || static_cast<size_t>(texture.sampler) >= _gltf.samplers.size()) {
            return;
        }
        const tinygltf::Sampler& sampler = _gltf.samplers[texture.sampler];
        const std::string uMode = toAddressMode(sampler.wrapS);
        const std::string vMode = toAddressMode(sampler.wrapT);
        if (uMode != "periodic") {
            setValue(shaderPath, "uaddressmode", VtValue(uMode), SdfValueTypeNames->String);
        }
        if (vMode != "periodic") {
            setValue(shaderPath, "vaddressmode", VtValue(vMode), SdfValueTypeNames->String);
        }
        // MaterialX has one filter for magnification and minification, so point sampling needs
        // both filters to be NEAREST.
        if (sampler.magFilter == TINYGLTF_TEXTURE_FILTER_NEAREST &&
            sampler.minFilter == TINYGLTF_TEXTURE_FILTER_NEAREST) {
            setValue(
              shaderPath, "filtertype", VtValue(std::string("closest")), SdfValueTypeNames->String);
        }
    }

    const tinygltf::Model& _gltf;
    const UsdData& _usd;
    const std::unordered_map<int, int>& _textureImages;
    const std::string& _srcAssetFilename;
    SdfAbstractData* _sdfData;
    std::string _materialName;
    SdfPath _parentPath;
    SdfPath _surfaceOutput;
    SdfPath _surfacePath;
    std::unordered_map<int, SdfPath> _texcoordReaders;
};

const tinygltf::Value*
findExtension(const tinygltf::Material& material, const char* name)
{
    auto it = material.extensions.find(name);
    return it != material.extensions.end() ? &it->second : nullptr;
}

// multiplyColor and multiplyOpacity multiply the base color and the alpha by the displayColor and
// displayOpacity primvars, which hold COLOR_0
void
writeGltfPbrNetwork(GltfPbrNetwork& n,
                    const tinygltf::Material& material,
                    bool multiplyColor,
                    bool multiplyOpacity)
{
    const tinygltf::PbrMetallicRoughness& pbr = material.pbrMetallicRoughness;

    // Base color and alpha. OPAQUE ignores the alpha.
    GfVec4f baseColorFactor(1.0f);
    if (pbr.baseColorFactor.size() == 4) {
        baseColorFactor = GfVec4f(pbr.baseColorFactor[0],
                                  pbr.baseColorFactor[1],
                                  pbr.baseColorFactor[2],
                                  pbr.baseColorFactor[3]);
    }
    const int alphaMode = material.alphaMode == "MASK" ? 1 : material.alphaMode == "BLEND" ? 2 : 0;
    SdfPath baseColor =
      n.image(textureRef(pbr.baseColorTexture),
              "base_color_image",
              "color4",
              baseColorFactor == GfVec4f(1.0f) ? VtValue() : VtValue(baseColorFactor),
              true);
    const GfVec3f baseColorRgb(baseColorFactor[0], baseColorFactor[1], baseColorFactor[2]);
    SdfPath rgb;
    if (!baseColor.IsEmpty()) {
        rgb = n.createNode(
          TfToken("base_color_rgb"), "ND_convert_color4_color3", SdfValueTypeNames->Color3f);
        n.connect(rgb.GetPrimPath(), "in", SdfValueTypeNames->Color4f, baseColor);
    }
    if (multiplyColor) {
        rgb = n.multiplyByPrimvar("base_color", "displayColor", false, rgb, VtValue(baseColorRgb));
    }
    // An unlit material is approximated by its base color emitted over a black, non-reflective
    // surface
    const bool unlit = findExtension(material, "KHR_materials_unlit") != nullptr;
    const std::string colorInput = unlit ? "emissive" : "base_color";
    if (!rgb.IsEmpty()) {
        n.connectSurface(colorInput, SdfValueTypeNames->Color3f, rgb);
    } else {
        n.setSurfaceValue(colorInput, VtValue(baseColorRgb), SdfValueTypeNames->Color3f);
    }
    if (alphaMode != 0) {
        n.setSurfaceValue("alpha_mode", VtValue(alphaMode), SdfValueTypeNames->Int);
        if (alphaMode == 1) {
            n.setSurfaceValue("alpha_cutoff",
                              VtValue(static_cast<float>(material.alphaCutoff)),
                              SdfValueTypeNames->Float);
        }
        SdfPath alpha;
        if (!baseColor.IsEmpty()) {
            alpha = n.extract(baseColor, "alpha_channel", 3);
        }
        if (multiplyOpacity) {
            alpha = n.multiplyByPrimvar(
              "alpha", "displayOpacity", true, alpha, VtValue(baseColorFactor[3]));
        }
        if (!alpha.IsEmpty()) {
            n.connectSurface("alpha", SdfValueTypeNames->Float, alpha);
        } else {
            n.setSurfaceValue("alpha", VtValue(baseColorFactor[3]), SdfValueTypeNames->Float);
        }
    }

    if (const tinygltf::Value* ext = findExtension(material, "KHR_materials_emissive_strength")) {
        n.setSurfaceValue("emissive_strength",
                          VtValue(static_cast<float>(readNumber(*ext, "emissiveStrength", 1.0))),
                          SdfValueTypeNames->Float);
    }
    if (unlit) {
        TF_WARN("Material '%s': KHR_materials_unlit is approximated as emission over a black, "
                "non-reflective surface",
                material.name.c_str());
        n.setSurfaceValue("base_color", VtValue(GfVec3f(0.0f)), SdfValueTypeNames->Color3f);
        n.setSurfaceValue("metallic", VtValue(0.0f), SdfValueTypeNames->Float);
        n.setSurfaceValue("specular", VtValue(0.0f), SdfValueTypeNames->Float);
        return;
    }

    // Metallic (B) and roughness (G)
    const TextureRef metallicRoughness = textureRef(pbr.metallicRoughnessTexture);
    n.floatInput("metallic", pbr.metallicFactor, metallicRoughness, 2);
    n.floatInput("roughness", pbr.roughnessFactor, metallicRoughness, 1);

    const tinygltf::NormalTextureInfo& normalInfo = material.normalTexture;
    TextureRef normal = textureRef(normalInfo.index, normalInfo.texCoord, normalInfo.extensions);
    normal.normalScale = static_cast<float>(normalInfo.scale);
    n.normalInput("normal", normal);

    // Occlusion (R), with occlusion = 1 + strength * (R - 1)
    const tinygltf::OcclusionTextureInfo& occlusionInfo = material.occlusionTexture;
    SdfPath occlusion =
      n.image(textureRef(occlusionInfo.index, occlusionInfo.texCoord, occlusionInfo.extensions),
              "occlusion_image",
              "vector3",
              VtValue(),
              false);
    if (!occlusion.IsEmpty()) {
        SdfPath value = n.extract(occlusion, "occlusion_channel", 0);
        if (occlusionInfo.strength != 1.0) {
            SdfPath mix =
              n.createNode(TfToken("occlusion_strength"), "ND_mix_float", SdfValueTypeNames->Float);
            n.setValue(mix.GetPrimPath(), "bg", VtValue(1.0f), SdfValueTypeNames->Float);
            n.connect(mix.GetPrimPath(), "fg", SdfValueTypeNames->Float, value);
            n.setValue(mix.GetPrimPath(),
                       "mix",
                       VtValue(static_cast<float>(occlusionInfo.strength)),
                       SdfValueTypeNames->Float);
            value = mix;
        }
        n.connectSurface("occlusion", SdfValueTypeNames->Float, value);
    }

    GfVec3f emissiveFactor(0.0f);
    if (material.emissiveFactor.size() == 3) {
        emissiveFactor = GfVec3f(
          material.emissiveFactor[0], material.emissiveFactor[1], material.emissiveFactor[2]);
    }
    const TextureRef emissive = textureRef(material.emissiveTexture);
    if (emissive.index >= 0 || emissiveFactor != GfVec3f(0.0f)) {
        n.colorInput("emissive", emissiveFactor, emissive);
    }

    if (const tinygltf::Value* ext = findExtension(material, "KHR_materials_ior")) {
        n.setSurfaceValue("ior",
                          VtValue(static_cast<float>(readNumber(*ext, "ior", 1.5))),
                          SdfValueTypeNames->Float);
    }
    if (const tinygltf::Value* ext = findExtension(material, "KHR_materials_transmission")) {
        n.floatInput("transmission",
                     readNumber(*ext, "transmissionFactor", 0.0),
                     textureRef(*ext, "transmissionTexture"),
                     0);
    }
    if (const tinygltf::Value* ext = findExtension(material, "KHR_materials_volume")) {
        n.floatInput("thickness",
                     readNumber(*ext, "thicknessFactor", 0.0),
                     textureRef(*ext, "thicknessTexture"),
                     1);
        // The glTF default distance is infinite: no attenuation, which is left unauthored
        double distance = 0.0;
        if (readDoubleValue(ext->Get("attenuationDistance"), distance)) {
            n.setSurfaceValue("attenuation_distance",
                              VtValue(static_cast<float>(distance)),
                              SdfValueTypeNames->Float);
        }
        n.setSurfaceValue("attenuation_color",
                          VtValue(readVec3(*ext, "attenuationColor", GfVec3f(1.0f))),
                          SdfValueTypeNames->Color3f);
    }
    if (const tinygltf::Value* ext = findExtension(material, "KHR_materials_specular")) {
        n.floatInput("specular",
                     readNumber(*ext, "specularFactor", 1.0),
                     textureRef(*ext, "specularTexture"),
                     3);
        n.colorInput("specular_color",
                     readVec3(*ext, "specularColorFactor", GfVec3f(1.0f)),
                     textureRef(*ext, "specularColorTexture"));
    }
    if (const tinygltf::Value* ext = findExtension(material, "KHR_materials_clearcoat")) {
        n.floatInput("clearcoat",
                     readNumber(*ext, "clearcoatFactor", 0.0),
                     textureRef(*ext, "clearcoatTexture"),
                     0);
        n.floatInput("clearcoat_roughness",
                     readNumber(*ext, "clearcoatRoughnessFactor", 0.0),
                     textureRef(*ext, "clearcoatRoughnessTexture"),
                     1);
        n.normalInput("clearcoat_normal", textureRef(*ext, "clearcoatNormalTexture"));
    }
    if (const tinygltf::Value* ext = findExtension(material, "KHR_materials_sheen")) {
        n.colorInput("sheen_color",
                     readVec3(*ext, "sheenColorFactor", GfVec3f(0.0f)),
                     textureRef(*ext, "sheenColorTexture"));
        n.floatInput("sheen_roughness",
                     readNumber(*ext, "sheenRoughnessFactor", 0.0),
                     textureRef(*ext, "sheenRoughnessTexture"),
                     3);
    }
    if (const tinygltf::Value* ext = findExtension(material, "KHR_materials_iridescence")) {
        n.floatInput("iridescence",
                     readNumber(*ext, "iridescenceFactor", 0.0),
                     textureRef(*ext, "iridescenceTexture"),
                     0);
        n.setSurfaceValue("iridescence_ior",
                          VtValue(static_cast<float>(readNumber(*ext, "iridescenceIor", 1.3))),
                          SdfValueTypeNames->Float);
        const float minimum = readNumber(*ext, "iridescenceThicknessMinimum", 100.0);
        const float maximum = readNumber(*ext, "iridescenceThicknessMaximum", 400.0);
        SdfPath lookup = n.image(textureRef(*ext, "iridescenceThicknessTexture"),
                                 "iridescence_thickness_image",
                                 "vector3",
                                 VtValue(),
                                 false);
        if (!lookup.IsEmpty()) {
            // thickness = minimum + (maximum - minimum) * G. The gltf_iridescence_thickness node of
            // MaterialX 1.39 swaps the two limits and uses another pivot, so it is not used.
            SdfPath mix = n.createNode(
              TfToken("iridescence_thickness"), "ND_mix_float", SdfValueTypeNames->Float);
            n.setValue(mix.GetPrimPath(), "bg", VtValue(minimum), SdfValueTypeNames->Float);
            n.setValue(mix.GetPrimPath(), "fg", VtValue(maximum), SdfValueTypeNames->Float);
            n.connect(mix.GetPrimPath(),
                      "mix",
                      SdfValueTypeNames->Float,
                      n.extract(lookup, "iridescence_thickness_channel", 1));
            n.connectSurface("iridescence_thickness", SdfValueTypeNames->Float, mix);
        } else {
            n.setSurfaceValue("iridescence_thickness", VtValue(maximum), SdfValueTypeNames->Float);
        }
    }
    if (const tinygltf::Value* ext = findExtension(material, "KHR_materials_anisotropy")) {
        const float strength = readNumber(*ext, "anisotropyStrength", 0.0);
        const float rotation = readNumber(*ext, "anisotropyRotation", 0.0);
        // gltf_anisotropy_image combines the direction (RG) and strength (B) of the texture with
        // the factors.
        SdfPath strengthOutput = n.textureNode(textureRef(*ext, "anisotropyTexture"),
                                               "anisotropy_image",
                                               "ND_gltf_anisotropy_image",
                                               SdfValueTypeNames->Float,
                                               "anisotropy_strength_out",
                                               false);
        if (!strengthOutput.IsEmpty()) {
            const SdfPath shaderPath = strengthOutput.GetPrimPath();
            SdfPath rotationOutput = createShaderOutput(
              n.sdfData(), shaderPath, "anisotropy_rotation_out", SdfValueTypeNames->Float);
            n.setValue(
              shaderPath, "anisotropy_strength", VtValue(strength), SdfValueTypeNames->Float);
            n.setValue(
              shaderPath, "anisotropy_rotation", VtValue(rotation), SdfValueTypeNames->Float);
            n.connectSurface("anisotropy_strength", SdfValueTypeNames->Float, strengthOutput);
            n.connectSurface("anisotropy_rotation", SdfValueTypeNames->Float, rotationOutput);
        } else {
            n.setSurfaceValue("anisotropy_strength", VtValue(strength), SdfValueTypeNames->Float);
            n.setSurfaceValue("anisotropy_rotation", VtValue(rotation), SdfValueTypeNames->Float);
        }
    }
    if (const tinygltf::Value* ext = findExtension(material, "KHR_materials_dispersion")) {
        n.setSurfaceValue("dispersion",
                          VtValue(static_cast<float>(readNumber(*ext, "dispersion", 0.0))),
                          SdfValueTypeNames->Float);
    }
}

} // namespace

void
writeGltfPbrMaterials(const tinygltf::Model& gltf,
                      const UsdData& usd,
                      const std::unordered_map<int, int>& textureImages,
                      const std::string& srcAssetFilename,
                      SdfAbstractData* sdfData)
{
    VtValue defaultPrim = sdfData->Get(SdfPath::AbsoluteRootPath(), SdfFieldKeys->DefaultPrim);
    if (!defaultPrim.IsHolding<TfToken>()) {
        return;
    }
    const SdfPath materialsPath = SdfPath::AbsoluteRootPath()
                                    .AppendChild(defaultPrim.UncheckedGet<TfToken>())
                                    .AppendChild(TfToken("Materials"));

    // Materials past the glTF ones are the importer's default material, which the glTF spec
    // defines as an empty material
    const tinygltf::Material defaultMaterial;
    const size_t materialCount =
      std::max({ gltf.materials.size(), usd.materials.size(), usd.openPbrMaterials.size() });
    for (size_t i = 0; i < materialCount; ++i) {
        const tinygltf::Material& material =
          i < gltf.materials.size() ? gltf.materials[i] : defaultMaterial;
        const std::string& name = !usd.materials.empty() && i < usd.materials.size()
                                    ? usd.materials[i].name
                                  : i < usd.openPbrMaterials.size() ? usd.openPbrMaterials[i].name
                                                                    : std::string();
        const SdfPath materialPath =
          name.empty() ? SdfPath() : materialsPath.AppendChild(TfToken(name));
        if (materialPath.IsEmpty() || !sdfData->HasSpec(materialPath)) {
            TF_WARN("No material prim for glTF material %zu '%s', skipping its gltf_pbr network",
                    i,
                    material.name.c_str());
            continue;
        }
        TF_DEBUG_MSG(
          FILE_FORMAT_GLTF, "Writing gltf_pbr network for material %s\n", materialPath.GetText());

        // The importer flags the materials of primitives with COLOR_0
        bool multiplyColor = false;
        bool multiplyOpacity = false;
        if (i < usd.openPbrMaterials.size()) {
            multiplyColor = usd.openPbrMaterials[i].multiplyDisplayColor;
            multiplyOpacity = usd.openPbrMaterials[i].multiplyDisplayOpacity;
        } else if (i < usd.materials.size()) {
            multiplyColor = usd.materials[i].multiplyDisplayColor;
            multiplyOpacity = usd.materials[i].multiplyDisplayOpacity;
        }

        GltfPbrNetwork network(
          gltf, usd, textureImages, srcAssetFilename, sdfData, materialPath, material.name);
        writeGltfPbrNetwork(network, material, multiplyColor, multiplyOpacity);
        createShaderOutput(
          sdfData, materialPath, "mtlx:surface", SdfValueTypeNames->Token, network.surfaceOutput());

        for (const auto& [extension, value] : material.extensions) {
            if (std::find(mappedExtensions.begin(), mappedExtensions.end(), extension) ==
                mappedExtensions.end()) {
                TF_WARN("Material '%s': %s has no gltf_pbr equivalent and is ignored",
                        material.name.c_str(),
                        extension.c_str());
            }
        }
    }
}

}
