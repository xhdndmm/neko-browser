#include "neko/graphics/font_library.h"

#include "neko/graphics/font_face.h"

#include "internal.h"

#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>

namespace neko::graphics {

struct FontLibrary::Impl
{
  mutable std::unordered_map<std::string, std::unique_ptr<FontFace>> faces;
  mutable std::mutex mutex;
};

FontLibrary::FontLibrary() : impl_(new Impl) {}

FontLibrary::~FontLibrary() = default;

bool FontLibrary::valid() const
{
  return SharedFreeTypeLibrary() != nullptr;
}

const FontFace* FontLibrary::LoadFace(const std::string& path, int face_index) const
{
  if (!valid()) {
    return nullptr;
  }
  // Face 0 keeps the plain path as its key; other collection faces get a
  // suffix so both can be cached at once.
  const std::string key = face_index == 0 ? path : path + "#" + std::to_string(face_index);
  std::lock_guard<std::mutex> lock(impl_->mutex);
  const auto it = impl_->faces.find(key);
  if (it != impl_->faces.end()) {
    return it->second.get();
  }
  auto face = std::make_unique<FontFace>(path, face_index);
  if (!face->valid()) {
    return nullptr;
  }
  const FontFace* raw = face.get();
  impl_->faces.emplace(key, std::move(face));
  return raw;
}

const FontFace* FontLibrary::LoadFaceFromMemory(const std::string& key,
                                                std::vector<uint8_t> data) const
{
  if (!valid() || data.empty()) {
    return nullptr;
  }
  std::lock_guard<std::mutex> lock(impl_->mutex);
  // A second registration of the same key keeps the first face (its bytes).
  const auto it = impl_->faces.find(key);
  if (it != impl_->faces.end()) {
    return it->second.get();
  }
  auto face = std::make_unique<FontFace>(key, std::move(data));
  if (!face->valid()) {
    return nullptr;
  }
  const FontFace* raw = face.get();
  impl_->faces.emplace(key, std::move(face));
  return raw;
}

} // namespace neko::graphics
