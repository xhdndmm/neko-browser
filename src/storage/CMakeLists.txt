# =============================================================================
# neko_storage — persistent profile data (Phase 10 preview).
#
# All persistent profile data lives in <profile>/profile.db (SQLite):
#   cookies / history / bookmarks / local_storage / preferences /
#   indexed_db tables and the AES-256-GCM encrypted password blob.
# SQLite is wrapped behind src/storage/src/sqlite_database.h and never leaks
# into public headers.  OpenSSL (Crypto) is used by the password store only.
# See docs/architecture/adr/0025-sqlite-storage.md.
# =============================================================================

find_package(OpenSSL REQUIRED)

add_library(neko_storage
  src/field_codec.cpp
  src/file_util.cpp
  src/sqlite_database.cpp
  src/cookie_store.cpp
  src/history_store.cpp
  src/bookmark_store.cpp
  src/local_storage.cpp
  src/session_storage.cpp
  src/preferences.cpp
  src/password_store.cpp
  src/json_value.cpp
  src/indexed_db.cpp
)
add_library(neko::storage ALIAS neko_storage)

target_compile_features(neko_storage PUBLIC cxx_std_20)
target_include_directories(neko_storage PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_link_libraries(neko_storage PUBLIC neko::url neko::base neko::platform
  neko::security
  PRIVATE SQLite3::SQLite3 OpenSSL::Crypto)
apply_compiler_warnings(neko_storage)
