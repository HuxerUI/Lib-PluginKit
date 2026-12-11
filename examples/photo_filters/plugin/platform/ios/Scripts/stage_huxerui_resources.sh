set -eu

destination="$TARGET_BUILD_DIR/$UNLOCALIZED_RESOURCES_FOLDER_PATH"
resources="$HUXERUI_CORE_BUILD_DIR/huxerui-ios/photo_studio_warm/resources/package"
if [ ! -f "$resources/huxerui/resources.bin" ]; then
  echo "error: HuxerUI resource package is missing: $resources" >&2
  exit 1
fi
cmake -E make_directory "$destination"
cmake -E copy_if_different "$HUXERUI_CORE_BUILD_DIR/plugin.json" "$destination/plugin.json"
cmake -E copy_directory "$resources" "$destination/HuxerUI"
