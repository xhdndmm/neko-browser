# CI（ci.yml）Windows vcpkg 依赖。
#
# libavif 默认不启用任何 AV1 解码器（vcpkg 端口没有 default-features），
# 必须显式选择 dav1d，否则 AVIF 解码在运行期返回 "No codec available"。
$ErrorActionPreference = 'Stop'

# libavif.pc 的 Requires.private 包含 libjpeg。显式启用 libyuv 的 jpeg
# 特性，确保 vcpkg 在校验 libavif.pc 前已经安装 libjpeg-turbo。
vcpkg install zlib libjpeg-turbo libwebp freetype openssl sqlite3 ffmpeg 'libyuv[jpeg]' 'libavif[dav1d]'
if ($LASTEXITCODE -ne 0) { throw "vcpkg install 失败（exit $LASTEXITCODE）" }
