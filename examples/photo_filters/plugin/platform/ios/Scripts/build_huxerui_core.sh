set -eu

: "${HUXERUI_HOME:?Set HUXERUI_HOME in Config/Local.xcconfig}"
: "${PHOTO_STUDIO_SDK:?Set PHOTO_STUDIO_SDK to the published Photo Studio SDK directory}"

architectures=$(printf '%s' "$ARCHS" | tr ' ' ';')
cmake -S "$PROJECT_DIR/../.." -B "$HUXERUI_CORE_BUILD_DIR" \
  -DCMAKE_SYSTEM_NAME=iOS \
  -DCMAKE_OSX_SYSROOT="$SDKROOT" \
  -DCMAKE_OSX_ARCHITECTURES="$architectures" \
  -DCMAKE_OSX_DEPLOYMENT_TARGET="$IPHONEOS_DEPLOYMENT_TARGET" \
  -DCMAKE_BUILD_TYPE="$CONFIGURATION" \
  -DHUXERUI_HOME="$HUXERUI_HOME" \
  -DPHOTO_STUDIO_SDK="$PHOTO_STUDIO_SDK" \
  -DHPK_BUILD_GENERATOR=OFF
cmake --build "$HUXERUI_CORE_BUILD_DIR" --target photo_studio_warm_huxerui_ios_core --parallel
