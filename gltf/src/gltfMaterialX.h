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
#pragma once
#include <fileformatutils/usdData.h>
#include <pxr/usd/sdf/abstractData.h>
#include <tiny_gltf.h>

#include <string>
#include <unordered_map>

namespace adobe::usd {

/// Writes a MaterialX network with a gltf_pbr surface for each glTF material, built from the glTF
/// material itself, and for the default material of primitives without a material, into the
/// material prims already written for \p usd. The surface is connected
/// to the material's mtlx surface output, so OpenPBR must not be written for the same layer.
///
/// \p textureImages maps glTF texture indices to indices into \p usd.images, and
/// \p srcAssetFilename is the asset the image paths are relative to (empty when the images are
/// written to the assets path).
void
writeGltfPbrMaterials(const tinygltf::Model& gltf,
                      const UsdData& usd,
                      const std::unordered_map<int, int>& textureImages,
                      const std::string& srcAssetFilename,
                      PXR_NS::SdfAbstractData* sdfData);

}
