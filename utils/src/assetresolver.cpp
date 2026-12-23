/*
Copyright 2024 Adobe. All rights reserved.
This file is licensed to you under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License. You may obtain a copy
of the License at http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software distributed under
the License is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR REPRESENTATIONS
OF ANY KIND, either express or implied. See the License for the specific language
governing permissions and limitations under the License.
*/
#include <fileformatutils/assetresolver.h>
#include <fileformatutils/debugCodes.h>
#include <pxr/base/work/withScopedParallelism.h>
#include <pxr/usd/ar/asset.h>

#include <algorithm>
#include <chrono>

using namespace PXR_NS;
namespace adobe::usd {

// Simple ArAsset that works as a wrapper around an image's data, which is computed by the first
// access if the image was left to compute. That happens outside the lock of the cache, so that
// different images of a package are computed in parallel.
// USD documents an ArInMemoryAsset, but it exists nowhere in the code.
// Ideally, when available, use that one instead of defining our own.
class ImageArAsset : public ArAsset
{
public:
    explicit ImageArAsset(ImageAsset&& image)
      : _state(std::make_shared<State>())
    {
        _state->image = std::move(image);
    }
    const std::vector<uint8_t>& getData() const
    {
        ImageAsset& image = _state->image;
        std::call_once(_state->computed, [&image] {
            if (image.compute) {
                // Isolated from other tasks, one of which could wait for this image. The GIL is
                // kept, since a thread that holds it could wait as well.
                WorkWithScopedParallelism([&image] { image.compute(image); },
                                          /*dropPythonGIL=*/false);
                image.compute = nullptr;
            }
        });
        return image.image;
    }
    virtual size_t GetSize() const override { return getData().size(); }

private:
    struct State
    {
        ImageAsset image;
        std::once_flag computed;
    };
    // Shared with the buffers, which have to outlive the asset
    std::shared_ptr<State> _state;

    virtual std::shared_ptr<const char> GetBuffer() const override
    {
        return std::shared_ptr<const char>(_state, (const char*)getData().data());
    }

    virtual size_t Read(void* buffer, size_t count, size_t offset) const override
    {
        const std::vector<uint8_t>& data = getData();
        if (offset >= data.size()) {
            return 0;
        }
        count = std::min(count, data.size() - offset);
        memcpy(buffer, data.data() + offset, count);
        return count;
    }

    virtual std::pair<FILE*, size_t> GetFileUnsafe() const override
    {
        std::pair<FILE*, size_t> p(0, 0);
        return p;
    }
};

void
AssetCacheSingleton::garbageCollectCacheExcluding(const std::string& excludedPath)
{
    using namespace std::chrono_literals;

    auto currentTime = std::chrono::steady_clock::now();
    std::lock_guard<std::recursive_mutex> lock(mAssetCacheMutex);

    // Garbage collect entries in the cache older than 60 seconds
    for (auto it = mAssetCache.begin(); it != mAssetCache.end();) {
        std::chrono::seconds timePassed =
          std::chrono::duration_cast<std::chrono::seconds>(currentTime - it->second.creationTime);
        if (timePassed > 60s && it->first != excludedPath) {
            TF_DEBUG_MSG(
              UTIL_PACKAGE_RESOLVER, "Removing cached items for package '%s'\n", it->first.c_str());
            it = mAssetCache.erase(it);
        } else {
            ++it;
        }
    }
}

void
AssetCacheSingleton::clearCache(const std::string& resolvedPackagePath)
{
    std::lock_guard lock(mAssetCacheMutex);
    mAssetCache.erase(resolvedPackagePath);
}

void
AssetCacheSingleton::populateCache(const std::string& resolvedPackagePath,
                                   std::vector<ImageAsset>&& images)
{
    std::lock_guard<std::recursive_mutex> lock(mAssetCacheMutex);

    auto it = mAssetCache.find(resolvedPackagePath);
    AssetMap& assetMap = mAssetCache[resolvedPackagePath];
    if (it == mAssetCache.end()) {
        assetMap.creationTime = std::chrono::steady_clock::now();
    }
    for (auto& imageAsset : images) {
        const std::string uri = imageAsset.uri;
        assetMap.assets[uri] = std::make_shared<ImageArAsset>(std::move(imageAsset));
    }
}

std::shared_ptr<ArAsset>
AssetCacheSingleton::acquireAsset(
  const std::string& resolvedPackagePath,
  const std::string& resolvedPackagedPath,
  std::stringstream& ss,
  std::function<void(const std::string&, std::vector<adobe::usd::ImageAsset>&)> readCache)
{
    AssetMap* assetMap = nullptr;
    std::lock_guard<std::recursive_mutex> lock(mAssetCacheMutex);

    auto it = mAssetCache.find(resolvedPackagePath);
    if (it != mAssetCache.end()) {
        TF_DEBUG_MSG(UTIL_PACKAGE_RESOLVER,
                     "%s: %p::%s Cached file",
                     resolvedPackagedPath.c_str(),
                     this,
                     ss.str().c_str());
        assetMap = &it->second;
    } else {
        TF_DEBUG_MSG(UTIL_PACKAGE_RESOLVER,
                     "%s: %p::%s Open file %s\n",
                     resolvedPackagedPath.c_str(),
                     this,
                     ss.str().c_str(),
                     resolvedPackagePath.c_str());
        std::vector<adobe::usd::ImageAsset> images;
        // While this thread waits for the reader's tasks it must not take others: one that needs
        // this cache would deadlock. The GIL is kept, since others may wait for the lock with it.
        WorkWithScopedParallelism(
          [&] { readCache(resolvedPackagePath, images); }, // to be defined in each plugin
          /*dropPythonGIL=*/false);

        populateCache(resolvedPackagePath, std::move(images));
        assetMap = &mAssetCache[resolvedPackagePath];
    }

    // Another thread can change or erase the map as soon as the lock is released
    auto assetIt = assetMap->assets.find(resolvedPackagedPath);
    return assetIt != assetMap->assets.end() ? assetIt->second : nullptr;
}

} // namespace adobe::usd
